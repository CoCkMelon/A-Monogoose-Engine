#!/usr/bin/env python3
"""Run the instrumented full-app browser probe on a disposable local origin.

The caller must build the --instrument bundle first. This wrapper owns the
HTTP server and ChromeDriver lifetime, and never reuses the player's profile.
"""
import argparse
import functools
import http.server
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('bundle', type=pathlib.Path, help='instrumented bundle directory')
    args = parser.parse_args()
    bundle = args.bundle.resolve(strict=True)
    if not (bundle / 'index.html').is_file() or not (bundle / 'games/biscuit.js').is_file():
        parser.error('bundle must contain index.html and games/biscuit.js')
    driver = shutil.which('chromedriver')
    if not driver and os.environ.get('CHROMEWEBDRIVER'):
        candidate = pathlib.Path(os.environ['CHROMEWEBDRIVER']) / 'chromedriver'
        if candidate.is_file():
            driver = str(candidate)
    if not driver:
        parser.error('chromedriver not found in PATH or CHROMEWEBDRIVER')
    handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(bundle))
    httpd = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler)
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    # ChromeDriver cannot inherit a socket; select an ephemeral loopback port.
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        port = sock.getsockname()[1]
    driver_url = f'http://127.0.0.1:{port}'
    env = os.environ.copy()
    env['AME_TEST_DRIVER_URL'] = driver_url
    env['AME_TEST_APP_URL'] = f'http://127.0.0.1:{httpd.server_port}'
    result = 1
    with tempfile.TemporaryFile(mode='w+') as log:
        process = None
        try:
            process = subprocess.Popen([driver, f'--port={port}'], stdout=log, stderr=subprocess.STDOUT)
            deadline = time.monotonic() + 20
            while True:
                if process.poll() is not None:
                    raise RuntimeError('ChromeDriver exited during startup')
                try:
                    with urllib.request.urlopen(driver_url + '/status', timeout=1) as response:
                        if response.status == 200:
                            break
                except (OSError, urllib.error.URLError):
                    pass
                if time.monotonic() >= deadline:
                    raise RuntimeError('ChromeDriver startup timed out')
                time.sleep(.1)
            for name in ('test_biscuit_full_browser.py', 'test_biscuit_reset_browser.py',
                         'test_biscuit_profile_browser.py'):
                script = pathlib.Path(__file__).with_name(name)
                result = subprocess.run([sys.executable, str(script)], env=env, timeout=180, check=False).returncode
                if result:
                    break
        except (RuntimeError, subprocess.TimeoutExpired) as exc:
            result = 1  # a timeout after an earlier pass must still fail the run
            print(f'browser test runner: {exc}', file=sys.stderr)
        finally:
            if process is not None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            if result:
                log.seek(0)
                print('ChromeDriver log:\n' + log.read(), file=sys.stderr)
            httpd.shutdown()
            thread.join()
            httpd.server_close()
    return result


if __name__ == '__main__':
    sys.exit(main())
