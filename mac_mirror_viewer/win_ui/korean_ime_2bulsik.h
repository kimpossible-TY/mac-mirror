#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mac_mirror {

enum class InputLanguage : uint8_t {
    English = 0,
    Korean  = 1,
};

struct LocalEchoKeyResult {
    bool handled = false;
    uint32_t group_id = 0;
    // True when this keystroke can be safely cancelled before network transmit
    // without changing macOS IME commit state relative to our local buffer.
    bool cancellable = false;
};

struct LocalEchoBackspaceResult {
    enum class Kind : uint8_t {
        None = 0,
        DeletedComposingJamo = 1,  // Deleted 1 jamo inside current composing Hangul syllable
        DeletedCommittedUnit = 2,  // Deleted 1 committed char/syllable in our local buffer
        BeyondLocalBuffer    = 3,  // Local buffer was already empty (user erasing pre-existing text)
    };

    Kind kind = Kind::None;
    uint32_t group_id = 0;
    bool allow_local_cancel = false;
};

// Pure C++17 KS X 5002 Korean 2-bulsik (두벌식) Hangul composition automaton +
// English/ASCII local echo buffer. Matches macOS 2-Set Korean IME semantics
// (compound vowels, compound finals, syllable splitting / 연음, and jamo-level
// BackSpace during composition vs whole-syllable BackSpace after commit).
class LocalTypingBuffer {
public:
    void SetLanguage(InputLanguage lang) noexcept {
        if (lang_ != lang) {
            CommitComposition();
            lang_ = lang;
        }
    }

    InputLanguage language() const noexcept { return lang_; }

    void ToggleLanguage() noexcept {
        SetLanguage(lang_ == InputLanguage::Korean ? InputLanguage::English : InputLanguage::Korean);
    }

    void Clear() {
        committed_.clear();
        ResetComposition();
        has_any_edit_ = false;
    }

    void CommitComposition() {
        if (!HasComposition()) return;
        const char16_t ch = ComposeCurrentChar();
        if (ch != 0) {
            // Once committed, a syllable cannot be partially cancelled as individual jamos.
            committed_.push_back(CommittedUnit{ch, comp_group_id_, /*cancellable=*/false});
        }
        ResetComposition();
    }

    bool HasComposition() const noexcept {
        return comp_cho_ >= 0 || comp_jung_ >= 0;
    }

    bool Empty() const noexcept {
        return committed_.empty() && !HasComposition();
    }

    bool has_any_edit() const noexcept { return has_any_edit_; }

    std::u16string CommittedTextUtf16() const {
        std::u16string out;
        out.reserve(committed_.size());
        for (const auto& u : committed_) {
            out.push_back(u.ch);
        }
        return out;
    }

    std::u16string ComposingTextUtf16() const {
        if (!HasComposition()) return {};
        const char16_t ch = ComposeCurrentChar();
        if (ch == 0) return {};
        return std::u16string(1, ch);
    }

    std::u16string FullTextUtf16() const {
        std::u16string out = CommittedTextUtf16();
        if (HasComposition()) {
            const char16_t ch = ComposeCurrentChar();
            if (ch != 0) out.push_back(ch);
        }
        return out;
    }

    // Processes a printable ASCII character (0x20..0x7E) typed on the physical keyboard.
    LocalEchoKeyResult ProcessAsciiChar(char ascii) {
        LocalEchoKeyResult res{};
        const uint8_t byte = static_cast<uint8_t>(ascii);
        if (byte < 0x20u || byte > 0x7Eu) {
            return res;
        }
        has_any_edit_ = true;

        if (lang_ == InputLanguage::English) {
            CommitComposition();
            const uint32_t gid = next_group_id_++;
            committed_.push_back(CommittedUnit{static_cast<char16_t>(byte), gid, /*cancellable=*/true});
            res.handled = true;
            res.group_id = gid;
            res.cancellable = true;
            return res;
        }

        // Korean 2-bulsik mode
        const int cho = MapAsciiToChoseong(ascii);
        if (cho >= 0) {
            return ProcessKoreanConsonant(cho);
        }
        const int jung = MapAsciiToJungseong(ascii);
        if (jung >= 0) {
            return ProcessKoreanVowel(jung);
        }

        // Non-jamo ASCII (space, digits, punctuation) commits any active Hangul syllable first.
        const bool committed_hangul = HasComposition();
        CommitComposition();
        const uint32_t gid = next_group_id_++;
        // If this key committed a Hangul syllable on macOS, do not allow cancelling it
        // out of the queue (otherwise macOS would leave the preceding syllable composing).
        const bool can_cancel = !committed_hangul;
        committed_.push_back(CommittedUnit{static_cast<char16_t>(byte), gid, can_cancel});
        res.handled = true;
        res.group_id = gid;
        res.cancellable = can_cancel;
        return res;
    }

    // Processes BackSpace matching macOS 2-Set Korean / English editing semantics.
    LocalEchoBackspaceResult ProcessBackspace() {
        LocalEchoBackspaceResult res{};
        has_any_edit_ = true;

        if (HasComposition()) {
            res.kind = LocalEchoBackspaceResult::Kind::DeletedComposingJamo;
            res.group_id = comp_group_id_;
            res.allow_local_cancel = comp_jamo_cancellable_.empty() ? false : comp_jamo_cancellable_.back();
            if (!comp_jamo_cancellable_.empty()) {
                comp_jamo_cancellable_.pop_back();
            }

            if (comp_jong_ > 0) {
                int first = 0;
                int second = 0;
                if (SplitCompoundJongseong(comp_jong_, &first, &second)) {
                    comp_jong_ = first;
                } else {
                    comp_jong_ = 0;
                }
            } else if (comp_jung_ >= 0) {
                int first = -1;
                int second = -1;
                if (SplitCompoundJungseong(comp_jung_, &first, &second)) {
                    comp_jung_ = first;
                } else {
                    comp_jung_ = -1;
                    if (comp_cho_ < 0) {
                        ResetComposition();
                    }
                }
            } else if (comp_cho_ >= 0) {
                ResetComposition();
            }
            return res;
        }

        if (!committed_.empty()) {
            const CommittedUnit unit = committed_.back();
            committed_.pop_back();
            res.kind = LocalEchoBackspaceResult::Kind::DeletedCommittedUnit;
            res.group_id = unit.group_id;
            res.allow_local_cancel = unit.cancellable;
            return res;
        }

        res.kind = LocalEchoBackspaceResult::Kind::BeyondLocalBuffer;
        res.allow_local_cancel = false;
        return res;
    }

private:
    struct CommittedUnit {
        char16_t ch = 0;
        uint32_t group_id = 0;
        bool cancellable = false;
    };

    // Choseong (19): ㄱ ㄲ ㄴ ㄷ ㄸ ㄹ ㅁ ㅂ ㅃ ㅅ ㅆ ㅇ ㅈ ㅉ ㅊ ㅋ ㅌ ㅍ ㅎ
    static constexpr char16_t kCompatibilityChoseong[19] = {
        0x3131, 0x3132, 0x3134, 0x3137, 0x3138, 0x3139, 0x3141, 0x3142, 0x3143, 0x3145,
        0x3146, 0x3147, 0x3148, 0x3149, 0x314A, 0x314B, 0x314C, 0x314D, 0x314E,
    };

    // Jungseong (21): ㅏ ㅐ ㅑ ㅒ ㅓ ㅔ ㅕ ㅖ ㅗ ㅘ ㅙ ㅚ ㅛ ㅜ ㅝ ㅞ ㅟ ㅠ ㅡ ㅢ ㅣ
    static constexpr char16_t kCompatibilityJungseong[21] = {
        0x314F, 0x3150, 0x3151, 0x3152, 0x3153, 0x3154, 0x3155, 0x3156, 0x3157, 0x3158, 0x3159,
        0x315A, 0x315B, 0x315C, 0x315D, 0x315E, 0x315F, 0x3160, 0x3161, 0x3162, 0x3163,
    };

    static int MapAsciiToChoseong(char c) noexcept {
        switch (c) {
            case 'r': return 0;   // ㄱ
            case 'R': return 1;   // ㄲ
            case 's': return 2;   // ㄴ
            case 'e': return 3;   // ㄷ
            case 'E': return 4;   // ㄸ
            case 'f': return 5;   // ㄹ
            case 'a': return 6;   // ㅁ
            case 'q': return 7;   // ㅂ
            case 'Q': return 8;   // ㅃ
            case 't': return 9;   // ㅅ
            case 'T': return 10;  // ㅆ
            case 'd': return 11;  // ㅇ
            case 'w': return 12;  // ㅈ
            case 'W': return 13;  // ㅉ
            case 'c': return 14;  // ㅊ
            case 'z': return 15;  // ㅋ
            case 'x': return 16;  // ㅌ
            case 'v': return 17;  // ㅍ
            case 'g': return 18;  // ㅎ
            // Shift on non-double consonants still maps to the base consonant in macOS 2-bulsik
            case 'S': return 2;
            case 'F': return 5;
            case 'A': return 6;
            case 'D': return 11;
            case 'C': return 14;
            case 'Z': return 15;
            case 'X': return 16;
            case 'V': return 17;
            case 'G': return 18;
            default: return -1;
        }
    }

    static int MapAsciiToJungseong(char c) noexcept {
        switch (c) {
            case 'k': case 'K': return 0;   // ㅏ
            case 'o':           return 1;   // ㅐ
            case 'i': case 'I': return 2;   // ㅑ
            case 'O':           return 3;   // ㅒ
            case 'j': case 'J': return 4;   // ㅓ
            case 'p':           return 5;   // ㅔ
            case 'u': case 'U': return 6;   // ㅕ
            case 'P':           return 7;   // ㅖ
            case 'h': case 'H': return 8;   // ㅗ
            case 'y': case 'Y': return 12;  // ㅛ
            case 'n': case 'N': return 13;  // ㅜ
            case 'b': case 'B': return 17;  // ㅠ
            case 'm': case 'M': return 18;  // ㅡ
            case 'l': case 'L': return 20;  // ㅣ
            default: return -1;
        }
    }

    // Maps choseong index (0..18) to single jongseong index (1..27), or 0 if invalid (ㄸ/ㅃ/ㅉ).
    static int ChoseongToJongseong(int cho) noexcept {
        static constexpr int kTable[19] = {
            1,   // ㄱ -> 1
            2,   // ㄲ -> 2
            4,   // ㄴ -> 4
            7,   // ㄷ -> 7
            0,   // ㄸ -> none
            8,   // ㄹ -> 8
            16,  // ㅁ -> 16
            17,  // ㅂ -> 17
            0,   // ㅃ -> none
            19,  // ㅅ -> 19
            20,  // ㅆ -> 20
            21,  // ㅇ -> 21
            22,  // ㅈ -> 22
            0,   // ㅉ -> none
            23,  // ㅊ -> 23
            24,  // ㅋ -> 24
            25,  // ㅌ -> 25
            26,  // ㅍ -> 26
            27,  // ㅎ -> 27
        };
        if (cho < 0 || cho >= 19) return 0;
        return kTable[cho];
    }

    // Maps single jongseong index (1..27) back to choseong index (0..18), or -1 if compound.
    static int JongseongToChoseong(int jong) noexcept {
        switch (jong) {
            case 1:  return 0;   // ㄱ
            case 2:  return 1;   // ㄲ
            case 4:  return 2;   // ㄴ
            case 7:  return 3;   // ㄷ
            case 8:  return 5;   // ㄹ
            case 16: return 6;   // ㅁ
            case 17: return 7;   // ㅂ
            case 19: return 9;   // ㅅ
            case 20: return 10;  // ㅆ
            case 21: return 11;  // ㅇ
            case 22: return 12;  // ㅈ
            case 23: return 14;  // ㅊ
            case 24: return 15;  // ㅋ
            case 25: return 16;  // ㅌ
            case 26: return 17;  // ㅍ
            case 27: return 18;  // ㅎ
            default: return -1;
        }
    }

    static int CombineJungseong(int first, int second) noexcept {
        if (first == 8) {  // ㅗ
            if (second == 0)  return 9;   // ㅘ
            if (second == 1)  return 10;  // ㅙ
            if (second == 20) return 11;  // ㅚ
        } else if (first == 13) {  // ㅜ
            if (second == 4)  return 14;  // ㅝ
            if (second == 5)  return 15;  // ㅞ
            if (second == 20) return 16;  // ㅟ
        } else if (first == 18) {  // ㅡ
            if (second == 20) return 19;  // ㅢ
        }
        return -1;
    }

    static bool SplitCompoundJungseong(int jung, int* first, int* second) noexcept {
        switch (jung) {
            case 9:  *first = 8;  *second = 0;  return true;  // ㅘ -> ㅗ + ㅏ
            case 10: *first = 8;  *second = 1;  return true;  // ㅙ -> ㅗ + ㅐ
            case 11: *first = 8;  *second = 20; return true;  // ㅚ -> ㅗ + ㅣ
            case 14: *first = 13; *second = 4;  return true;  // ㅝ -> ㅜ + ㅓ
            case 15: *first = 13; *second = 5;  return true;  // ㅞ -> ㅜ + ㅔ
            case 16: *first = 13; *second = 20; return true;  // ㅟ -> ㅜ + ㅣ
            case 19: *first = 18; *second = 20; return true;  // ㅢ -> ㅡ + ㅣ
            default: return false;
        }
    }

    static int CombineJongseong(int first_jong, int second_jong) noexcept {
        if (first_jong == 1 && second_jong == 19) return 3;   // ㄱ+ㅅ = ㄳ
        if (first_jong == 4) {
            if (second_jong == 22) return 5;                  // ㄴ+ㅈ = ㄵ
            if (second_jong == 27) return 6;                  // ㄴ+ㅎ = ㄶ
        }
        if (first_jong == 8) {
            if (second_jong == 1)  return 9;                  // ㄹ+ㄱ = ㄺ
            if (second_jong == 16) return 10;                 // ㄹ+ㅁ = ㄻ
            if (second_jong == 17) return 11;                 // ㄹ+ㅂ = ㄼ
            if (second_jong == 19) return 12;                 // ㄹ+ㅅ = ㄽ
            if (second_jong == 25) return 13;                 // ㄹ+ㅌ = ㄾ
            if (second_jong == 26) return 14;                 // ㄹ+ㅍ = ㄿ
            if (second_jong == 27) return 15;                 // ㄹ+ㅎ = ㅀ
        }
        if (first_jong == 17 && second_jong == 19) return 18; // ㅂ+ㅅ = ㅄ
        return 0;
    }

    static bool SplitCompoundJongseong(int jong, int* first_jong, int* second_jong) noexcept {
        switch (jong) {
            case 3:  *first_jong = 1;  *second_jong = 19; return true;  // ㄳ
            case 5:  *first_jong = 4;  *second_jong = 22; return true;  // ㄵ
            case 6:  *first_jong = 4;  *second_jong = 27; return true;  // ㄶ
            case 9:  *first_jong = 8;  *second_jong = 1;  return true;  // ㄺ
            case 10: *first_jong = 8;  *second_jong = 16; return true;  // ㄻ
            case 11: *first_jong = 8;  *second_jong = 17; return true;  // ㄼ
            case 12: *first_jong = 8;  *second_jong = 19; return true;  // ㄽ
            case 13: *first_jong = 8;  *second_jong = 25; return true;  // ㄾ
            case 14: *first_jong = 8;  *second_jong = 26; return true;  // ㄿ
            case 15: *first_jong = 8;  *second_jong = 27; return true;  // ㅀ
            case 18: *first_jong = 17; *second_jong = 19; return true;  // ㅄ
            default: return false;
        }
    }

    char16_t ComposeCurrentChar() const noexcept {
        if (comp_cho_ >= 0 && comp_jung_ >= 0) {
            return static_cast<char16_t>(
                0xAC00 + (comp_cho_ * 21 + comp_jung_) * 28 + comp_jong_);
        }
        if (comp_cho_ >= 0) {
            return kCompatibilityChoseong[comp_cho_];
        }
        if (comp_jung_ >= 0) {
            return kCompatibilityJungseong[comp_jung_];
        }
        return 0;
    }

    void ResetComposition() noexcept {
        comp_cho_ = -1;
        comp_jung_ = -1;
        comp_jong_ = 0;
        comp_group_id_ = 0;
        comp_jamo_cancellable_.clear();
    }

    LocalEchoKeyResult ProcessKoreanConsonant(int cho) {
        LocalEchoKeyResult res{};
        res.handled = true;

        // Case 1: Empty composition -> start new syllable with choseong
        if (!HasComposition()) {
            comp_cho_ = cho;
            comp_jung_ = -1;
            comp_jong_ = 0;
            comp_group_id_ = next_group_id_++;
            comp_jamo_cancellable_.assign(1, true);
            res.group_id = comp_group_id_;
            res.cancellable = true;
            return res;
        }

        // Case 2: Have cho + jung, no jong yet -> attach single jongseong if legal
        if (comp_cho_ >= 0 && comp_jung_ >= 0 && comp_jong_ == 0) {
            const int jong = ChoseongToJongseong(cho);
            if (jong > 0) {
                comp_jong_ = jong;
                comp_jamo_cancellable_.push_back(true);
                res.group_id = comp_group_id_;
                res.cancellable = true;
                return res;
            }
        }

        // Case 3: Have cho + jung + jong -> try compound jongseong (e.g. ㄹ+ㄱ = ㄺ)
        if (comp_cho_ >= 0 && comp_jung_ >= 0 && comp_jong_ > 0) {
            const int jong2 = ChoseongToJongseong(cho);
            if (jong2 > 0) {
                const int combined = CombineJongseong(comp_jong_, jong2);
                if (combined > 0) {
                    comp_jong_ = combined;
                    comp_jamo_cancellable_.push_back(true);
                    res.group_id = comp_group_id_;
                    res.cancellable = true;
                    return res;
                }
            }
        }

        // Otherwise: commit previous syllable and start new composition with cho.
        // Mark this keystroke non-cancellable because it commits the previous syllable on macOS.
        CommitComposition();
        comp_cho_ = cho;
        comp_jung_ = -1;
        comp_jong_ = 0;
        comp_group_id_ = next_group_id_++;
        comp_jamo_cancellable_.assign(1, false);
        res.group_id = comp_group_id_;
        res.cancellable = false;
        return res;
    }

    LocalEchoKeyResult ProcessKoreanVowel(int jung) {
        LocalEchoKeyResult res{};
        res.handled = true;

        // Case 1: Empty composition -> bare vowel
        if (!HasComposition()) {
            comp_cho_ = -1;
            comp_jung_ = jung;
            comp_jong_ = 0;
            comp_group_id_ = next_group_id_++;
            comp_jamo_cancellable_.assign(1, true);
            res.group_id = comp_group_id_;
            res.cancellable = true;
            return res;
        }

        // Case 2: Have choseong only -> combine cho + jung
        if (comp_cho_ >= 0 && comp_jung_ < 0) {
            comp_jung_ = jung;
            comp_jamo_cancellable_.push_back(true);
            res.group_id = comp_group_id_;
            res.cancellable = true;
            return res;
        }

        // Case 3: Have jung (with or without cho) and no jong -> try compound vowel (e.g. ㅗ+ㅏ=ㅘ)
        if (comp_jung_ >= 0 && comp_jong_ == 0) {
            const int combined = CombineJungseong(comp_jung_, jung);
            if (combined >= 0) {
                comp_jung_ = combined;
                comp_jamo_cancellable_.push_back(true);
                res.group_id = comp_group_id_;
                res.cancellable = true;
                return res;
            }
        }

        // Case 4: Have cho + jung + jong -> syllable split (연음)!
        if (comp_cho_ >= 0 && comp_jung_ >= 0 && comp_jong_ > 0) {
            int carry_cho = -1;
            int first_jong = 0;
            int second_jong = 0;
            if (SplitCompoundJongseong(comp_jong_, &first_jong, &second_jong)) {
                comp_jong_ = first_jong;
                carry_cho = JongseongToChoseong(second_jong);
            } else {
                carry_cho = JongseongToChoseong(comp_jong_);
                comp_jong_ = 0;
            }
            // Commit the shortened first syllable
            CommitComposition();
            // Start the next syllable with the carried consonant + new vowel.
            // Mark non-cancellable because cancelling this vowel would prevent the split on macOS.
            comp_cho_ = carry_cho;
            comp_jung_ = jung;
            comp_jong_ = 0;
            comp_group_id_ = next_group_id_++;
            // Two logical jamos in new composition (carried consonant + vowel), neither cancellable past split
            comp_jamo_cancellable_.clear();
            if (carry_cho >= 0) comp_jamo_cancellable_.push_back(false);
            comp_jamo_cancellable_.push_back(false);
            res.group_id = comp_group_id_;
            res.cancellable = false;
            return res;
        }

        // Otherwise: commit previous vowel/syllable and start standalone vowel
        CommitComposition();
        comp_cho_ = -1;
        comp_jung_ = jung;
        comp_jong_ = 0;
        comp_group_id_ = next_group_id_++;
        comp_jamo_cancellable_.assign(1, false);
        res.group_id = comp_group_id_;
        res.cancellable = false;
        return res;
    }

    InputLanguage lang_ = InputLanguage::English;
    std::vector<CommittedUnit> committed_;
    int comp_cho_ = -1;
    int comp_jung_ = -1;
    int comp_jong_ = 0;
    uint32_t comp_group_id_ = 0;
    std::vector<bool> comp_jamo_cancellable_;
    uint32_t next_group_id_ = 1;
    bool has_any_edit_ = false;
};

}  // namespace mac_mirror
