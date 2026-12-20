"""Generate an offline-readable Colab notebook from the tested trainer."""
import json
from pathlib import Path


def cell(kind, content):
    entry = dict(cell_type=kind, metadata={}, source=content.splitlines(True))
    if kind == "code":
        entry.update(execution_count=None, outputs=[])
    return entry


def build():
    source = Path(__file__).with_name("train.py").read_text().split('\nif __name__ == "__main__":')[0]
    return dict(nbformat=4, nbformat_minor=0,
                metadata={"kernelspec": {"name": "python3", "display_name": "Python 3"},
                          "colab": {"name": "mac-mirror 개인화 학습", "provenance": []},
                          "accelerator": "GPU"},
                cells=[
                    cell("markdown", """# mac-mirror 개인화 학습

맥에서 기록한 **앱 전환 200건**부터 학습합니다. 스크롤 보정은 맥에서 실시간으로 처리합니다.
이 노트북은 암호화된 묶음을 Colab 런타임 메모리에서 열어 GRU와 Transformer를 비교합니다.
실행 전 코드를 확인하고 본인 전용 런타임을 사용하세요. 앱 사용 순서가 복호화되므로 런타임을 공유하지 마세요.

1. Google Drive를 연결합니다. 기본 백업 경로를 바꿨다면 아래 폴더를 수정하세요.
2. 맥의 **mac-mirror 설정 → Colab 키 내보내기**로 Drive 밖에 키를 저장합니다.
3. 모든 셀을 실행하고 요청이 표시되면 키 파일 하나를 선택합니다. 키를 노트북에 붙여넣지 마세요.
4. 완료 후 **런타임 → 연결 해제 및 런타임 삭제**를 선택합니다. 키는 안전한 곳에 별도로 보관하세요.
"""),
                    cell("code", """from google.colab import drive
from pathlib import Path
drive.mount('/content/drive')
DATASET = Path('/content/drive/MyDrive/mac-mirror/Datasets-v1')
assert (DATASET / 'store.id').is_file(), 'Drive의 백업 경로와 동기화를 확인하세요.'
print('암호화된 묶음', len(list(DATASET.glob('*.mmlearn'))))
"""),
                    cell("markdown", """## 학습 및 검증

시간순으로 앞 70%를 학습에, 다음 10%를 모델 선택에, 마지막 20%를 평가에 씁니다.
두 방식 모두 각 전환을 맞혀 본 뒤에만 그 결과로 온라인 예측기를 갱신합니다.
후보 규칙이 12회 이상 사용되고, 전체 정확도가 기존 방식보다 높으면서 최소 75%일 때만 저장합니다.
후보 예측의 최근 최대 32건 중 적중률이 12회 이후 75% 미만으로 떨어지면 해당 후보를 제외합니다.
모델은 실행 코드나 화면 파일을 포함하지 않습니다.
"""),
                    cell("code", source),
                    cell("code", """from google.colab import files

def run_private_training():
    # Do not write the key to the mounted Drive or print it in a cell output.
    cwd = os.getcwd()
    with tempfile.TemporaryDirectory(dir='/content') as local:
        try:
            os.chdir(local)
            uploaded = files.upload()
            if len(uploaded) != 1 or len(next(iter(uploaded.values()))) != 32:
                raise ValueError('mac-mirror 키 파일 하나를 선택하세요.')
            return run_training(DATASET, next(iter(uploaded.values())))
        finally:
            os.chdir(cwd)

report = run_private_training()
print(json.dumps(report, indent=2))
"""),
                    cell("markdown", """**collecting**이면 전환 기록을 더 모으세요. **keep_online**이면 현재 예측기를 유지합니다.
**candidate_saved**이면 Drive의 **Datasets-v1/candidate.mmmodel**을 맥 helper가 다음 동기화 때 확인합니다.
자동 백업과 학습이 켜져 있어야 합니다. 성능 수치는 이 데이터 안에서의 앱 전환 정확도입니다.
실제 표시 지연과 최종 화면의 일치는 Windows 뷰어에서 별도로 확인해야 합니다.
""")])


if __name__ == "__main__":
    out = Path(__file__).with_name("mac-mirror-Colab.ipynb")
    out.write_text(json.dumps(build(), ensure_ascii=False, indent=1) + "\n")
