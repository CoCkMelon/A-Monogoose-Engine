"""Regression: a second browser-test timeout must fail the aggregate run."""
import importlib.util
import pathlib
import subprocess
import sys
import tempfile
from unittest import mock

runner_path = pathlib.Path(__file__).with_name('run_biscuit_full_browser.py')
spec = importlib.util.spec_from_file_location('biscuit_runner', runner_path)
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)

with tempfile.TemporaryDirectory() as directory:
    bundle = pathlib.Path(directory)
    (bundle / 'games').mkdir()
    (bundle / 'index.html').write_text('test only')
    (bundle / 'games' / 'biscuit.js').write_text('test only')
    first = subprocess.CompletedProcess(args=['first'], returncode=0)
    timeout = subprocess.TimeoutExpired(cmd='second', timeout=180)
    with mock.patch.object(sys, 'argv', [str(runner_path), str(bundle)]), \
         mock.patch.object(runner.subprocess, 'run', side_effect=[first, timeout]) as run:
        assert runner.main() != 0, 'second test timeout must not report success'
        assert run.call_count == 2
print('PASS runner rejects timeout after an earlier successful test')
