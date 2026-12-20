"""Integration test for the shipping helper, using no Mac screen or input."""
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

root = Path(__file__).resolve().parents[2]
binary = Path(sys.argv[1]).resolve()
prior = Path((root / 'build/learning/last-test').read_text().strip())


def wait_status(path, expected):
    deadline = time.monotonic() + 20
    seen = {}
    while time.monotonic() < deadline:
        if path.is_file():
            seen = json.loads(path.read_text())
            if expected(seen):
                return seen
        time.sleep(0.1)
    raise TimeoutError(seen)


with tempfile.TemporaryDirectory(dir=root / 'build/learning') as d:
    folder = Path(d)
    test_home = folder / 'home'
    test_home.mkdir()
    shutil.copyfile(prior / 'test-home/learning.key', test_home / 'learning.key')
    (test_home / 'learning.key').chmod(0o600)
    shutil.copytree(prior / 'cloud', folder / 'cloud')
    env = dict(os.environ, MAC_MIRROR_LEARNING_HOME=str(test_home))
    subprocess.run([binary, '--learning-restore', folder/'disk', folder/'cloud'], check=True,
                   env=env, stdout=subprocess.DEVNULL)
    # Simulate a backup that still lacks the most recently written SSD file.
    files = sorted((folder/'disk/Learning-v1').glob('*.mmlearn'))
    backup = folder / 'cloud/Datasets-v1' / files[-1].name
    backup.unlink()
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    proc = subprocess.Popen([binary, '--bind', '127.0.0.1', '--port', str(port)], env=env)
    try:
        status_file = test_home / 'status.json'
        status = wait_status(status_file, lambda row: row['backupCount'] == len(files))
        assert status['transitions']==639 and status['wheels']==8, status
        assert status['model'] in ('GRU', 'TRANSFORMER')
        assert not status['storageIssue'] and not status['backupIssue']
        assert files[-1].read_bytes() == backup.read_bytes()
        assert (test_home/'current.mmmodel').read_bytes() == (backup.parent/'candidate.mmmodel').read_bytes()
        print('PASS installed helper restored, reloaded 639 switches and 8 wheels, auto-copied missing batch and promoted', status['model'])
        assert proc.poll() is None
    finally:
        proc.terminate()
        proc.wait(timeout=5)
