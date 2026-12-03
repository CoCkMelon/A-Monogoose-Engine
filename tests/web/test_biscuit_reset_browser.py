"""Manual full-app reset test; run ONLY with an instrumented disposable origin.

Use run_biscuit_full_browser.py for an isolated server and ChromeDriver.
The test intentionally seeds an unknown setting and must not use player data.
"""
import json
import os
import time
import urllib.request

root = os.environ.get('AME_TEST_DRIVER_URL', 'http://127.0.0.1:9515')
app = os.environ.get('AME_TEST_APP_URL', 'http://127.0.0.1:8773') + '/index.html'


def req(path, data=None, method=None):
    request = urllib.request.Request(root + path,
        data=None if data is None else json.dumps(data).encode(),
        headers={'Content-Type': 'application/json'}, method=method)
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.load(response)['value']


session = req('/session', {'capabilities': {'alwaysMatch': {
    'browserName': 'chrome', 'goog:chromeOptions': {'args': [
        '--headless=new', '--no-sandbox', '--disable-dev-shm-usage',
        '--enable-webgl', '--use-gl=angle', '--use-angle=swiftshader',
        '--enable-unsafe-swiftshader', '--window-size=1280,900']},
    'goog:loggingPrefs': {'browser': 'ALL'}}}})
base = '/session/' + session['sessionId']


def js(script, args=None):
    return req(base + '/execute/sync', {'script': script, 'args': args or []})


def wait(message, pred):
    deadline = time.monotonic() + 35
    while time.monotonic() < deadline:
        result = js('let c=document.querySelector("[data-factory=AmeBiscuit]");'
                    'return {ready:!!c._mod,status:c.querySelector(".st").textContent, '
                    'dirty:!!(c._mod&&c._mod.ameBiscuitDirty)}')
        if pred(result):
            print(message, result, flush=True)
            return
        time.sleep(.2)
    raise RuntimeError((message, result))


def wait_log(text):
    deadline = time.monotonic() + 35
    while time.monotonic() < deadline:
        entries = req(base + '/se/log', {'type': 'browser'})
        if text in json.dumps(entries):
            return
        time.sleep(.2)
    raise RuntimeError('missing browser log: ' + text)


def start():
    js('let c=document.querySelector("[data-factory=AmeBiscuit]");'
       'c.scrollIntoView();c.querySelector("button").click()')
    wait('started', lambda s: s['ready'])


def click(action):
    js('document.querySelector("[data-action="+arguments[0]+"]").click()',
       ['_biscuit_request_' + action])


def read():
    return js('return document.querySelector("[data-factory=AmeBiscuit]")._mod.'
              'ameTestRead("/biscuit-prefs/biscuit-settings.toml")')


def save():
    click('watch_save')
    wait('saved', lambda s: 'Saved to browser storage' in s['status'] and not s['dirty'])


def reset():
    click('watch_reset')
    wait('reset', lambda s: 'reset to default' in s['status'].lower())


def refresh():
    req(base + '/refresh', {})
    start()


try:
    req(base + '/url', {'url': app})
    start()
    req(base + '/se/log', {'type': 'browser'})
    click('watch_toggle')
    wait_log('debug watch off')
    save()
    assert 'false' in read()
    refresh()
    reset()
    assert 'false' in read(), 'reset must not implicitly save'
    refresh()
    assert 'false' in read(), 'unsaved reset must not persist'
    reset()
    save()
    assert 'true' in read()
    refresh()
    assert 'true' in read(), 'saved reset must restore'
    # A local write with a failed browser sync must remain prominently visible
    # after reset, even though the live reset itself is still allowed.
    js('document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestMode("fail")')
    click('watch_save')
    wait('injected sync failure', lambda s: 'sync failed' in s['status'].lower() and s['dirty'])
    req(base + '/se/log', {'type': 'browser'})
    click('watch_reset')
    wait_log('debug watch reset to default')
    wait('reset retains sync failure', lambda s: 'sync failed' in s['status'].lower() and s['dirty'])
    click('sync_retry')
    wait('retry saved', lambda s: 'Saved to browser storage' in s['status'] and not s['dirty'])
    js('document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestMode("hold")')
    click('watch_save')
    wait('sync pending', lambda s: 'Saving to browser storage' in s['status'] and s['dirty'])
    req(base + '/se/log', {'type': 'browser'})
    click('watch_reset')
    wait_log('debug watch reset to default')
    wait('reset retains busy warning', lambda s: 'saving in progress' in s['status'].lower() and s['dirty'])
    js('document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestRelease()')
    wait('held sync saved', lambda s: 'Saved to browser storage' in s['status'] and not s['dirty'])
    bad = '[settings]\n"debug.watch"=false\nfuture=2\n'
    js('let m=document.querySelector("[data-factory=AmeBiscuit]")._mod;'
       'm.ameTestSeed("/biscuit-prefs/biscuit-settings.toml",arguments[0])', [bad])
    for _ in range(100):
        done = js('return document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestSeedDone')
        if done is True:
            break
        if done:
            raise RuntimeError(('seed failed', done))
        time.sleep(.1)
    else:
        raise RuntimeError('seed timeout')
    refresh()
    reset()
    wait('reset reports protected file', lambda s: 'save disabled to protect' in s['status'].lower())
    click('watch_save')
    wait('unknown settings protected', lambda s: 'settings save failed or is disabled' in s['status'].lower())
    assert read() == bad
    print('PASS Biscuit reset, explicit persistence and unknown-settings protection', flush=True)
finally:
    req(base, method='DELETE')
