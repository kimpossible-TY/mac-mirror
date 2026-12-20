"""Bundle only the Windows viewer that passed the Windows smoke test."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
from zipfile import ZipFile, ZIP_DEFLATED

ROOT = Path(__file__).resolve().parents[2]
VIEWER = ROOT / "build/windows-ci/mac_mirror_viewer/mac-mirror-viewer.exe"
SCRIPT = ROOT / "mac_vnc_tunnel.py"


def launcher(switch, scroll):
    if switch not in ("auto", "off") or scroll not in ("auto", "off"):
        raise ValueError("Invalid prediction policy")
    return (f"""@echo off
setlocal
cd /d "%~dp0"
python mac_vnc_tunnel.py --connect --viewer ".\\mac-mirror-viewer.exe" --helper-port 5901 --predictive-switch {switch} --predictive-scroll {scroll} %*
if errorlevel 1 pause
""").replace("\n", "\r\n").encode("ascii")


def package(smoke, live, out):
    result = json.loads((smoke / "result.json").read_text())
    if not (result["passed"] and result["coreExit"] == result["viewerExit"] == 0):
        raise ValueError("Windows test failed")
    viewer = VIEWER.read_bytes()
    digest = hashlib.sha256(viewer).hexdigest()
    if f"{digest}  {VIEWER.relative_to(ROOT)}" not in (smoke / "SHA256SUMS").read_text().splitlines():
        raise ValueError("Viewer changed after Windows validation")
    config = dict(predictive_switch="auto", predictive_scroll="auto")
    if live:
        subprocess.run(["shasum", "-a", "256", "-c", str(live / "SHA256SUMS")], cwd=ROOT, check=True)
        report = json.loads(subprocess.check_output(
            ["python3", "tools/windows-ci/live/desktop_check.py", str(live)], cwd=ROOT))
        if report != json.loads((live / "summary.json").read_text()):
            raise ValueError("Measurements changed")
        config = report["policy"]
    notes = f"""mac-mirror 개인화 뷰어

압축을 새 폴더에 풀고 기존 Python과 Tailscale 환경에서 실행하세요.
- Start.cmd  앱 전환 {config['predictive_switch']} / 스크롤 {config['predictive_scroll']}
- Prediction-On.cmd  두 예측 기능 켜기
- Prediction-Off.cmd  두 기능을 끄고 현재 연결의 장기 학습 중단

auto는 예측 조건을 만족할 때만 미리보기를 표시합니다.
Start.cmd의 스크롤이 off이면 일반 스크롤 보간은 유지하고 새 스크롤 표본은 수집하지 않습니다.
스크롤 이동량까지 학습하려면 Mac에서 학습을 켠 뒤 Prediction-On.cmd로 연결하세요.

Mac의 mac-mirror 설정에서 학습 폴더와 자동 백업을 지정하세요.
Mac helper에 손쉬운 사용 및 외장 디스크 접근 권한이 필요합니다.
목적지를 직접 지정하려면 명령 프롬프트에서 Start.cmd --host <Mac의 Tailscale IP>를 사용하세요.
여러 Mac이 있으면 --host로 지정하세요. 포트 5900과 5901을 인터넷에 공개하지 마세요.
미리보기의 '이전 화면' 표시는 현재 내용이 달라질 수 있다는 뜻입니다.
키, 학습 데이터, 캡처 화면은 이 배포 파일에 포함되지 않습니다.
"""
    files = {VIEWER.name: viewer, SCRIPT.name: SCRIPT.read_bytes(), "LICENSE": (ROOT/"LICENSE").read_bytes(),
             "Start.cmd": launcher(config["predictive_switch"], config["predictive_scroll"]),
             "Prediction-On.cmd": launcher("auto", "auto"), "Prediction-Off.cmd": launcher("off", "off"),
             "README-ko.txt": notes.replace("\n", "\r\n").encode("utf-8-sig")}
    files["SHA256SUMS"] = "".join(f"{hashlib.sha256(v).hexdigest()}  {k}\n"
                                   for k, v in sorted(files.items())).encode("ascii")
    out.parent.mkdir(exist_ok=True, parents=True)
    with ZipFile(out, "w", compression=ZIP_DEFLATED, compresslevel=9) as archive:
        for name, content in files.items():
            archive.writestr(name, content)
    with ZipFile(out) as check:
        if check.testzip() or any(check.read(k) != v for k, v in files.items()):
            raise ValueError("Archive integrity check failed")
    print(out, out.stat().st_size, config)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("windows_run", type=Path)
    parser.add_argument("--live", type=Path)
    parser.add_argument("--out", type=Path, default=ROOT/"build/learning/mac-mirror-Windows.zip")
    args = parser.parse_args()
    package(args.windows_run.resolve(), args.live.resolve() if args.live else None, args.out)
