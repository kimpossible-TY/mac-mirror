# mac-mirror 개인화 학습

## 처음 설정하기

1. 저장소 루트에서 `bash mac_mirror_helper/install_launchagent.sh`를 실행합니다. 이미 설치한 맥에서는 재설치할 필요가 없습니다.
2. Finder에서 `~/Applications/mac-mirror 설정.app`을 엽니다. **앱 전환과 스크롤 패턴 학습**을 켜세요.
3. **주 저장소**에 로컬 폴더 또는 외장 SSD의 쓰기 가능한 폴더를 선택합니다. 처음 설치하는 맥의 기본 위치는 `~/Library/Application Support/mac-mirror`입니다.
4. **암호화된 묶음 자동 백업**을 켜고 Google Drive 동기화 폴더를 선택합니다. 노트북의 기본 경로는 내 드라이브의 `mac-mirror`입니다. **설정 저장**을 누릅니다.
5. **복구 키 내보내기**로 복구 키를 백업 폴더와 다른 안전한 곳에 보관하세요. 키를 분실하면 암호화된 파일을 복원할 수 없습니다.
6. Windows에서 이번 빌드의 뷰어와 `mac_vnc_tunnel.py`를 함께 사용하세요. 기존 설치 프로그램이 내려받는 버전에는 새 학습 기능이 없을 수 있습니다.

Windows ZIP을 새 폴더에 풀고 Python과 Tailscale이 있는 환경에서 실행하세요. `Start.cmd`는 패키지에 포함된 `README-ko.txt`의 기본값을 사용합니다. L4 측정 결과로 만든 패키지는 전환과 스크롤의 기본값을 각각 결정합니다. 스크롤이 `off`이면 일반 보간은 유지하고 새 이동량 표본은 수집하지 않습니다. 두 예측과 스크롤 학습을 함께 쓰려면 `Prediction-On.cmd`로 연결하세요. `Prediction-Off.cmd`는 그 연결에서 두 예측과 장기 학습을 모두 중단합니다.

로그인 helper가 권한을 받아야 합니다. **시스템 설정 → 개인정보 보호 및 보안 → 손쉬운 사용**에서 `~/.local/bin/mac-mirror-helper`를 켜세요. 추가할 때 파일 선택 창에서 ⌘⇧G로 경로를 입력할 수 있습니다. 외장 디스크 접근 요청을 허용하고 **파일 및 폴더**에서 해당 프로그램의 이동식 볼륨 권한도 확인하세요. 비밀번호나 인증 코드를 공유할 필요는 없습니다.

업데이트 후 스위치가 켜져 있는데도 로그인 서비스가 `trusted: false`를 표시하면 이전 실행 파일의 권한이 남아 있을 수 있습니다. **기기 제어 및 데이터 접근** 목록에서 기존 `mac-mirror-helper`만 선택해 **−**로 제거합니다. **+**를 누르고 ⌘⇧G로 `~/.local/bin/mac-mirror-helper`를 선택한 뒤 macOS에서 승인하세요. 터미널과 로그인 서비스의 권한은 다를 수 있으므로 아래 명령의 첫 줄에서 로그인 서비스의 상태를 확인합니다.

```sh
~/.local/bin/mac-mirror-helper --learning-status
~/.local/bin/mac-mirror-helper --learning-backup
```

첫 명령은 로그인 서비스가 남긴 최근 상태와 저장 경로를 출력합니다. `trusted`가 참인지, `storageIssue`와 `backupIssue`가 비었는지 확인합니다. `pending`은 메모리에서 대기하는 건수이고 `skipped`는 대기열이 차서 건너뛴 건수입니다. `connected`는 학습 가능한 뷰어와 창이 있을 때만 켜집니다. 두 번째 명령은 수동 백업과 같습니다. 백업 완료는 동기화 폴더의 복사본이 일치한다는 뜻입니다. Google Drive에서 서버 동기화 완료 여부를 따로 확인할 수 있습니다.

## 맥 자체에서 자동 재학습하기

맥에서 학습과 자동 백업을 켠 뒤, 저장소 루트에서 `bash tools/learning/install_local.sh`를 한 번 실행합니다. 설치에는 uv와 Python 3.13용 PyTorch, NumPy, cryptography가 필요합니다. 설치 프로그램은 주 저장소의 `.trainer/venv`에 Python 패키지를 설치합니다. 주 저장소를 다른 디스크로 옮긴 뒤 기존 디스크를 분리하려면 새 경로에서 설치 명령을 다시 실행하세요. macOS가 Python의 이동식 볼륨이나 Drive 접근을 요청할 수 있습니다.

- 로그인 시와 이후 5분마다 저장된 앱 전환을 확인합니다. 보관 기간 안에서 최근 8,192건까지 사용합니다. 휠 데이터는 기존 온라인 보정에만 사용합니다.
- 최초 200건, 이후 새 전환 500건 또는 새 전환이 있는 상태로 이전 평가 후 7일이 지나면 재학습합니다. 모델이 제외되면 이전 평가 이후 전환 12건부터 재학습을 앞당깁니다.
- 전원에 연결되어 있고 뷰어가 학습 중이지 않으며 맥의 입력이 2분 이상 없을 때 우선 실행합니다. 24시간 대기 후에는 전원 연결 또는 배터리 50% 이상이면 진행합니다. PyTorch CPU 학습 스레드는 최대 2개입니다.
- 시간순 70%로 GRU와 Transformer를 학습하고 10%로 후보를 고릅니다. 마지막 20%에서 후보를 12회 이상 사용하고 정확도 75% 이상이며 온라인 예측기와 현재 모델을 모두 이길 때만 적용합니다. 동점이면 교체하지 않습니다.
- 기존 helper와 호환되도록 백업 동기화 폴더에 암호화된 `candidate.mmmodel`을 원자적으로 교체합니다. helper가 다음 백업 검사에서 읽습니다. 동기화 폴더는 로컬에서 접근 가능해야 하며 자동 백업을 끄면 로컬 모델 교체와 재학습을 일시 정지합니다. Colab 연결, 키 업로드, 원격 GPU는 필요 없습니다. 같은 폴더에 Colab 후보를 동시에 쓰지 마세요.
- 실제 모델 예측 12회부터 최근 최대 32회 적중률이 75% 미만이면 helper가 즉시 온라인 예측으로 복귀합니다. 학습 서비스가 다음 검사에서 이전 모델도 최근 평가 기준을 통과하면 복원하고, 그렇지 않으면 온라인 복귀를 저장합니다. 마지막에 제외한 예측 규칙과 동일한 후보는 다시 채택하지 않습니다.

설정 창의 **맥 자동 학습**에서 진행 상황을 봅니다. 자세한 상태는 아래 명령으로 확인합니다. `autolearn.json`에는 마지막 비교 점수와 채택 여부가 기록됩니다. 서비스만 제거하려면 `bash tools/learning/install_local.sh --remove`를 실행하세요. 개인 기록과 현재 모델, Python 패키지는 남습니다.

```sh
launchctl print "gui/$(id -u)/com.taeyoung.mac-mirror-trainer"
cd "$HOME/Library/Application Support/mac-mirror"
cat trainer-status.json autolearn.json
```

### 맥의 학습 장치 선택

새 설치의 기본값은 PyTorch CPU입니다. 로컬 환경을 변경할 때 아래 명령 중 하나만 실행하세요. 옵션 없이 재설치하면 마지막 선택을 유지합니다. 실행 중인 미러링 helper와 학습 키는 교체하지 않습니다.

```sh
bash tools/learning/install_local.sh --backend mlx
bash tools/learning/install_local.sh --backend mps
bash tools/learning/install_local.sh --backend cpu
```

MLX와 MPS는 Apple GPU에서 학습합니다. MLX는 정상 실행 중 PyTorch를 불러오지 않습니다. GPU 사용에 실패하면 같은 기록으로 CPU에서 다시 학습합니다. GPU 프로세스가 중간에 종료되면 다음 학습 시도에 CPU를 사용합니다. 복구 시에도 후보 검증과 롤백 기준은 동일합니다. `trainer-status.json`의 `backend`는 선택한 방식이며 `last_device`는 평가를 완료한 최근 장치입니다. `autolearn.json`의 `report`에는 모델별 학습 횟수, 점수, CPU 복구 시 원인이 기록됩니다.

### 같은 맥에서 측정 재현

macmon과 uv가 있는 Apple Silicon 맥에서 아래 명령을 사용합니다. 작업 폴더를 매번 새로 만들고 개인 기록은 읽지 않습니다. MLX와 PyTorch의 난수 생성기는 다르므로 가중치를 복사한 별도 테스트로 예측값과 기울기를 대조합니다.

```sh
mkdir -p build/learning
d=$(mktemp -d "$PWD/build/learning/benchmark.XXXXXX")
uv venv --python 3.13 "$d/venv"
py="$d/venv/bin/python"
uv pip install --python "$py" torch==2.16.0 mlx==0.33.0 mlx-metal==0.33.0 numpy==2.5.5 cryptography==51.0.1
"$py" -I -B test/learning/parity_mlx.py
"$py" -I -B test/learning/bench_m2.py --out "$d/results" --rounds 3 --sizes 200 1000 5000
"$py" test/learning/summarize_m2.py "$d/results"
"$py" -I -B test/learning/bench_m2.py --out "$d/mixed" --mixed --process-energy --rounds 3 --sizes 1000
"$py" test/learning/summarize_m2.py "$d/mixed"
```

매번 별도 프로세스를 실행하고 순서를 순환합니다. `--mixed`는 반복 패턴에 다른 앱 전환을 섞습니다. `fit_s`는 라이브러리 로딩 후 모델 학습과 평가, `seconds`는 프로세스 시작부터 종료까지입니다. `footprint`는 macOS의 최대 메모리 사용량(MiB)입니다. `chip_power`와 `chip_j`는 macmon이 측정한 실행 구간의 칩 전체 평균 전력(W)과 에너지(J)입니다. 다른 앱의 부하가 반영됩니다. 앞뒤 2초 평균을 뺀 `extra_j`는 부하가 변할 때 음수가 될 수 있어 프로세스 자체의 소비량으로 해석하지 않습니다.

`--process-energy`는 Mac용 명령어 라인 도구로 측정용 프로그램을 빌드합니다. 학습 프로세스가 종료될 때 macOS의 `proc_pid_rusage`에서 [`ri_energy_nj`](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/sys/resource.h)을 읽어 줄 단위의 `accounted_j`로 기록합니다. 이 값은 GPU와 메모리를 포함한 칩 전체 소비량을 보장하지 않으므로 보조 지표로만 사용하고 `chip_j`와 합산하지 않습니다.

## 저장 위치와 보관

| 위치 | 보관하는 항목 |
| --- | --- |
| 맥의 Application Support/mac-mirror | 설정, 상태, 32바이트 학습 키, 검증한 모델 |
| 주 저장소의 Learning-v1 | 암호화한 앱 전환과 스크롤 묶음, 저장소 확인 파일 |
| 백업 폴더의 Datasets-v1 | 암호화한 묶음의 복사본, 저장소 확인 파일, Colab 후보 모델 |
| Windows 뷰어 메모리 | 창 캐시, 스크롤 타일, 현재 연결의 입력 보정값 |

학습 중인 뷰어가 포커스를 잃으면 기록을 중단합니다. 비정상 연결은 최대 6초 뒤 만료됩니다. 손쉬운 사용이 허용되지 않거나 보안 입력으로 표시된 동안에는 수집하지 않습니다. 기록에는 키로 변환한 앱 식별자 순서, 입력 방식, 휠 입력량, 확인한 화면 이동량, 응답 지연이 들어갑니다. 날짜와 순서는 묶음 이름에서 확인할 수 있습니다. 화면, 앱 이름, 창 제목, URL, 클립보드와 입력한 문자열은 학습 파일에 넣지 않습니다. 사용 패턴이 담긴 기록이므로 복구 키와 함께 공유하지 마세요.

- 보통 60초마다, 대기 기록이 128건을 넘거나 연결이 끝날 때 저장을 시도합니다. SSD 연결이 끊기면 최대 2,048건을 메모리에서 기다립니다. 앱 종료 시 미저장 기록이 사라질 수 있습니다.
- 로그인할 때 보관 기간 안의 앱 전환과 스크롤을 **각각 최근 8,192건**까지 복원합니다. 설정의 최근 기록 수는 이 범위에서 표시됩니다. 스크롤이 많아도 앱 전환 학습 이력이 밀려나지 않습니다.
- 저장소를 바꾸면 검증된 묶음을 복사하고 설정을 전환합니다. 이전 폴더는 그대로 두므로 원본 삭제는 검증 이후에 직접 결정하세요.
- 주 저장소의 기본 한도는 90일과 512MB입니다. 묶음 파일의 크기를 기준으로 합니다. 자동 백업이 켜져 있으면 백업 사본이 일치할 때만 원본을 정리합니다. 백업 대기로 한도가 차면 새 파일 기록을 일시 중지합니다. Drive 백업은 자동 삭제하지 않습니다.
- 복원할 때 백업 폴더를 지정하고 **주 저장소**에 새 폴더를 선택한 다음 **백업 복원**을 누르세요. 새 맥에서 처음 복원할 때는 설정 저장에 앞서 복원을 선택하고 이전 키를 불러오세요. 기존 키를 덮어쓰지 않습니다.

## 예측과 모델 교체

맥은 최근 앱 전환의 1~4개 앱 문맥별로 최대 32건의 투표를 기억합니다. 3건 이상이 있고 75% 이상 일치할 때만 다음 앱을 추천합니다. 앱 식별자는 뷰어가 현재 연결에서 이미 본 앱 번호로 다시 변환합니다. 뷰어는 실제 전환이 확인된 창과 위치가 일치할 때만 이전 화면을 표시합니다. 가려지지 않은 다른 창은 현재 RFB 화면 안에서 미리 갱신할 수 있습니다. 최소화된 창을 따로 캡처하지 않습니다.

스크롤은 앱과 입력 방식별로 최근 32건의 이동량을 확인합니다. 최소 4건의 표본 중 75% 이상이 중앙값의 20% 이내에 있을 때 보정값을 제공합니다. 현재 문서의 첫 관측이 이 값과 15% 이내로 일치하면 기본 3회보다 일찍 예측을 시작할 수 있습니다. 되돌아가는 행은 화면 겹침이 완전히 일치할 때만 메모리에서 재사용합니다.

### 선택 사항 · Colab으로 직접 학습하는 경우

1. 실제 **앱 전환 200건**이 쌓인 뒤 백업 폴더의 Drive 동기화를 확인하고 [노트북](mac-mirror-Colab.ipynb)을 본인 전용 Colab에서 엽니다. 스크롤 건수는 이 기준에 포함하지 않습니다. 맥에 표시하는 건수는 주 저장소 기준이며 Colab에서는 실제 Drive에 있는 기록으로 다시 계산합니다.
2. Drive를 연결하고 필요한 경우 노트북의 DATASET 폴더를 수정합니다. 키 파일은 세션에만 올리세요. 노트북에 키를 입력하거나 Drive에 같이 보관하지 마세요.
3. 노트북은 최근 최대 50,000건을 시간순으로 학습 70%, 모델 선택 10%, 최종 평가 20%로 나눕니다. GRU와 Transformer가 예측한 결과를 최대 8개 앱의 문맥별 규칙으로 변환합니다. 맥은 PyTorch 코드를 실행하지 않습니다.
4. 평가할 때 온라인 예측기는 각 정답을 확인한 뒤 다음 전환에 반영합니다. 후보 규칙을 12번 이상 사용하고 전체 정확도가 75% 이상이면서 온라인 예측기를 이긴 경우에만 암호화한 `candidate.mmmodel`을 만듭니다. 정확도가 같으면 기존 모델을 유지합니다. 맥은 학습과 자동 백업이 켜져 있을 때 동기화된 후보의 인증과 형식을 확인하고 적용합니다. 평가와 실제 사용 모두 후보 예측을 12회 이상 관측한 뒤 최근 최대 32회의 적중률이 75% 미만이면 온라인 예측으로 돌아갑니다. 맥 설정에는 이 경우 **온라인 · 후보 제외**로 표시합니다.
5. 노트북의 실행을 마치면 Colab 런타임을 삭제하세요. 맥의 온라인 학습과 백업은 자동으로 동작하며 Colab은 사용자가 실행할 때만 GPU를 사용합니다.

## 검증 명령

저장소 루트에서 실행합니다. 테스트용 키와 합성 기록은 무시되는 `build/learning` 아래에서만 만듭니다.

```sh
mkdir -p build/learning
./mac_mirror_helper/build.sh build/learning/mac-mirror-helper
uv venv --python 3.13 build/learning/venv
uv pip install --python build/learning/venv/bin/python torch cryptography numpy nbformat
test/learning/run.sh
test/learning/colab.sh build/learning/venv/bin/python
python3 test/learning/helper.py build/learning/mac-mirror-helper
build/learning/venv/bin/python test/learning/autolearn.py build/learning/mac-mirror-helper
test/learning/ui.sh
test/learning/loopback.sh
python3 -m unittest discover -s test -v
bash tools/windows-ci/build.sh
```

`test/learning/ui.sh`는 전용 AppKit 테스트 창에만 입력을 보내며 다른 창이나 시스템 설정은 조작하지 않습니다. `test/learning/loopback.sh`는 합성 화면을 로컬 RFB로 두 번 전송합니다. 현재 세션만 학습한 경우와 이전 세션 기록까지 활용한 경우의 전환 예측, 스크롤 예측과 타일 재사용 횟수를 `build/learning/loopback/comparison.json`에 기록합니다. 이 검사는 맥 화면과 클라우드 GPU를 사용하지 않습니다. 실제 L4 검증과 배포 패키지 생성 방법은 [Windows 테스트 안내](../windows-ci/README.md)에 있습니다.

### 맥에서 실제 창으로 학습과 복원 확인하기

이 선택 검사는 잠금이 풀린 맥에서 Chrome과 텍스트 편집기의 테스트 창을 직접 전환하고 스크롤합니다. 실행 앱에 화면 기록과 손쉬운 사용 권한이 필요합니다. 로그인 서비스가 실행 중이고 설치한 helper와 `build/learning/mac-mirror-helper`가 같은 버전일 때 실행하세요. L4 실화면 검사와 동시에 실행하지 마세요.

```sh
mkdir -p build/live
swiftc -O tools/windows-ci/live/Desktop.swift -o build/live/Desktop
python3 test/learning/desktop_helper.py --live
```

로그인 서비스에서는 두 앱을 구분하는지만 확인합니다. 같은 helper를 별도 포트에서 실행해 임시 키로 앱 전환 9건과 스크롤 10건을 기록합니다. 임시 백업의 내용이 일치하고 재시작 후 두 앱의 스크롤 이동량과 다음 앱 예측이 복원되는지 확인합니다. 테스트 기록은 개인 학습 폴더와 Drive에 추가되지 않습니다.
