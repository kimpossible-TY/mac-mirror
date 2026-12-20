import Foundation
import CryptoKit

struct LearnedHints: Equatable {
    var enabled = false
    var target = 0
    var visibleWindow = 0
    var stepGain = 0
    var pixelGain = 0
    var json: String {
        "\"learning\":\(enabled),\"switch_prior\":\(target),\"visible_prior\":\(visibleWindow),\"step_gain_milli\":\(stepGain),\"pixel_gain_milli\":\(pixelGain),"
    }
}

// Colab exports predictions, never executable code or arbitrary PyTorch weights.
// All validation scores are computed on a chronological holdout.
struct DistilledModel: Codable {
    struct Rule: Codable {
        let history: [String]
        let next: String
        let confidence: Int
        let support: Int
    }
    let version: Int
    let architecture: String
    let training: Int
    let validation: Int
    let correct: Int
    let baseline: Int
    let candidateUses: Int
    let rules: [Rule]

    static func load(_ data: Data, key: SymmetricKey) throws -> DistilledModel {
        let clear = try LearningStore.unseal(data, key, LearningStore.modelDomain)
        let m = try JSONDecoder().decode(Self.self, from: clear)
        guard m.version == 1, ["gru", "transformer"].contains(m.architecture),
              m.training >= 128, (32...1000000).contains(m.validation),
              (12...m.validation).contains(m.candidateUses),
              (0...m.validation).contains(m.correct), (0...m.validation).contains(m.baseline),
              m.correct > m.baseline, m.correct * 100 >= m.validation * 75,
              !m.rules.isEmpty, m.rules.count <= 2048, m.rules.allSatisfy({
                  $0.support >= 3 && (800...1000).contains($0.confidence) &&
                  LearningEvent(history: $0.history, next: $0.next).valid
              }) else { throw LearningProblem("모델의 검증 정확도 또는 표본 수가 부족합니다.") }
        return m
    }
}

struct Personalization {
    private var transitions: [[String]: [String]] = [:]
    private var gains: [String: [Int]] = [:]
    private var rules: [[String]: String] = [:]
    private var onlineScores: [Bool] = []
    private var ids: [String: Int] = [:]
    private(set) var history: [String] = []
    private(set) var context = 0
    private var lastBundle = ""

    mutating func disconnect() {
        history = []
        ids = [:]
        context = 0
        lastBundle = ""
    }

    mutating func resumeSession(from live: Self) {
        history = live.history
        ids = live.ids
        context = live.context
        lastBundle = live.lastBundle
    }

    mutating func install(_ model: DistilledModel?) {
        rules.removeAll()
        for rule in model?.rules ?? [] { rules[rule.history] = rule.next }
        onlineScores.removeAll()
    }

    // Short suffixes tolerate a new app, long ones disambiguate A-B-A-C.
    // Bound each vote to recent examples to track changed habits.
    mutating func learn(_ e: LearningEvent) {
        guard e.valid, let app = e.history.last else { return }
        if let next = e.next {
            for length in 1...min(e.history.count, 4) {
                let k = Array(e.history.suffix(length))
                if transitions.count >= 4096 && transitions[k] == nil {
                    transitions.removeValue(forKey: transitions.startIndexKey)
                }
                transitions[k] = Array(((transitions[k] ?? []) + [next]).suffix(32))
            }
        } else if let source = e.source, let units = e.units, let dy = e.displacement {
            let k = app + String(source)
            if gains.count >= 1024 && gains[k] == nil { gains.removeValue(forKey: gains.startIndexKey) }
            gains[k] = Array(((gains[k] ?? []) + [abs(1000 * dy / units)]).suffix(32))
        }
    }

    var rejectedCandidate: Bool {
        onlineScores.count >= 12 && onlineScores.filter({ $0 }).count * 4 < onlineScores.count * 3
    }

    private func neuralPrediction() -> String? {
        guard !history.isEmpty, !rules.isEmpty, !rejectedCandidate else { return nil }
        for length in (1...history.count).reversed() {
            if let next = rules[Array(history.suffix(length))] { return next }
        }
        return nil
    }

    func prediction() -> String? {
        if let candidate = neuralPrediction() { return candidate }
        guard !history.isEmpty else { return nil }
        for length in (1...min(4, history.count)).reversed() {
            guard let samples = transitions[Array(history.suffix(length))], samples.count >= 3 else { continue }
            let counts = Dictionary(grouping: samples, by: { $0 })
            if let best = counts.max(by: { $0.value.count < $1.value.count }),
               best.value.count * 4 >= samples.count * 3 { return best.key }
            return nil
        }
        return nil
    }

    private func gain(_ source: Int) -> Int {
        guard let app = history.last, let samples = gains[app + String(source)], samples.count >= 4 else { return 0 }
        let median = samples.sorted()[samples.count / 2]
        let stable = samples.filter { abs($0 - median) * 5 <= median }.count
        return stable * 4 >= samples.count * 3 ? median : 0
    }

    var hints: LearnedHints {
        LearnedHints(enabled: true, target: prediction().flatMap { ids[$0] } ?? 0,
                     stepGain: gain(0), pixelGain: gain(1))
    }

    mutating func focus(bundle: String, context: Int, key: SymmetricKey) -> LearningEvent? {
        guard !bundle.isEmpty, context > 0 else { disconnect(); return nil }
        if bundle == lastBundle && self.context == context { return nil }
        let token = LearningStore.token(bundle, key)
        if ids.count >= 128 { disconnect() }
        ids[token] = context
        self.context = context
        lastBundle = bundle
        guard history.last != token else { return nil }
        let event = history.isEmpty ? nil : LearningEvent(history: history, next: token)
        if let prediction = neuralPrediction() {
            onlineScores = Array((onlineScores + [prediction == token]).suffix(32))
        }
        if let event { learn(event) }
        history = Array((history + [token]).suffix(8))
        return event
    }

    struct Wheel: Decodable {
        var cmd: String
        var ctx: Int
        var source: Int
        var units: Int
        var dy: Int
        var latency: Int
    }

    mutating func feedback(_ data: Data) -> LearningEvent? {
        guard context > 0, data.count <= 256, let app = history.last,
              let w = try? JSONDecoder().decode(Wheel.self, from: data),
              w.cmd == "learn_wheel", w.ctx == context else { return nil }
        let e = LearningEvent(app: app, source: w.source, units: w.units, displacement: w.dy, latency: w.latency)
        guard e.valid else { return nil }
        learn(e)
        return e
    }
}

private extension Dictionary {
    var startIndexKey: Key { self[startIndex].key }
}
