"""Disposable full-app profile picker/download regression; never use player data."""
import json
import os
import pathlib
import tempfile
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

with tempfile.TemporaryDirectory() as directory:
    folder = pathlib.Path(directory)
    session = req('/session', {'capabilities': {'alwaysMatch': {
        'browserName': 'chrome', 'goog:chromeOptions': {'args': [
            '--headless=new', '--no-sandbox', '--disable-dev-shm-usage',
            '--enable-webgl', '--use-gl=angle', '--use-angle=swiftshader',
            '--enable-unsafe-swiftshader', '--window-size=1280,900'],
            'prefs': {'download.default_directory': str(folder),
                      'download.prompt_for_download': False,
                      'profile.default_content_setting_values.automatic_downloads': 1}},
        'goog:loggingPrefs': {'browser': 'ALL'}}}})
    base = '/session/' + session['sessionId']
    def js(script, args=None):
        return req(base + '/execute/sync', {'script': script, 'args': args or []})
    def wait(message, pred):
        deadline = time.monotonic() + 35
        while time.monotonic() < deadline:
            state = js('let c=document.querySelector("[data-factory=AmeBiscuit]");'
                       'return {ready:!!c._mod,status:c.querySelector(".st").textContent,'
                       'profile:c.querySelector("[data-profile-status]").textContent,'
                       'dirty:!!(c._mod&&c._mod.ameBiscuitDirty)}')
            if pred(state):
                print(message, state, flush=True)
                return state
            time.sleep(.1)
        raise RuntimeError((message, state))
    def wait_log(text):
        deadline = time.monotonic() + 35
        while time.monotonic() < deadline:
            entries = req(base + '/se/log', {'type': 'browser'})
            if text in json.dumps(entries): return
            time.sleep(.1)
        raise RuntimeError('missing browser log: ' + text)
    def toggle(expected):
        req(base + '/se/log', {'type': 'browser'})
        click('[data-action="_biscuit_request_watch_toggle"]')
        wait_log('debug watch ' + expected)
    def start():
        js('let c=document.querySelector("[data-factory=AmeBiscuit]");'
           'c.scrollIntoView();c.querySelector("button").click()')
        wait('started', lambda s: s['ready'])
    def refresh():
        req(base + '/refresh', {})
        start()
    def click(selector):
        js('document.querySelector(arguments[0]).click()', [selector])
    def status_clear():
        js('document.querySelector("[data-profile-status]").textContent=""')
    def import_bytes(name, data, result):
        path = folder / name
        path.write_bytes(data)
        status_clear()
        element = req(base + '/element', {'using':'css selector', 'value':'[data-profile-file]'})
        element_id = element['element-6066-11e4-a52e-4f735466cecf']
        req(base + '/element/' + element_id + '/value', {'text': str(path), 'value': list(str(path))})
        wait(result, lambda s: result in s['profile'].lower())
    def download():
        for previous in folder.glob('biscuit-settings-profile*.toml'):
            previous.unlink()
        status_clear()
        click('[data-profile-export]')
        wait('export requested', lambda s: 'download requested' in s['profile'].lower())
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            downloads = list(folder.glob('biscuit-settings-profile*.toml'))
            if downloads:
                return downloads[0].read_text(encoding='utf-8')
            time.sleep(.1)
        raise RuntimeError('profile download timed out')
    def read_file():
        return js('return document.querySelector("[data-factory=AmeBiscuit]")._mod.'
                  'ameTestRead("/biscuit-prefs/biscuit-settings.toml")')
    def save():
        click('[data-action="_biscuit_request_watch_save"]')
        wait('saved', lambda s: 'Saved to browser storage' in s['status'] and not s['dirty'])
    try:
        req(base + '/url', {'url': app})
        start()
        assert 'true' in download()
        # Browser download errors are visible instead of a stale success.
        js('window.savedCreateObjectURL=URL.createObjectURL;'
           'URL.createObjectURL=function(){throw new Error("injected download error")};')
        status_clear()
        click('[data-profile-export]')
        wait('download failure', lambda s: 'could not start profile download' in s['profile'].lower())
        js('URL.createObjectURL=window.savedCreateObjectURL')
        assert 'true' in download()
        js('let m=document.querySelector("[data-factory=AmeBiscuit]")._mod;'
           'window.savedProfileExport=m.ameProfileExportBytes;'
           'm.ameProfileExportBytes=function(){throw new Error("injected wasm export error")};')
        status_clear()
        click('[data-profile-export]')
        wait('export failure', lambda s: 'could not start profile download' in s['profile'].lower())
        js('document.querySelector("[data-factory=AmeBiscuit]")._mod.ameProfileExportBytes=window.savedProfileExport')
        # An older file read failing late must not replace a newer success notice.
        js('window.originalProfileRead=File.prototype.arrayBuffer;'
           'window.slowProfileRejected=false;'
           'File.prototype.arrayBuffer=function(){if(this.name!=="slow.toml")'
           'return window.originalProfileRead.call(this);'
           'return new Promise(function(resolve,reject){setTimeout(function(){'
           'window.slowProfileRejected=true;reject(new Error("injected read error"));},2000);});};')
        import_bytes('slow.toml', b'[settings]\n"debug.watch"=false\n', 'reading profile')
        import_bytes('newer.toml', b'[settings]\n"debug.watch"=true\n', 'profile applied in memory')
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline and not js('return window.slowProfileRejected'):
            time.sleep(.1)
        assert js('return window.slowProfileRejected'), 'injected file read did not reject'
        wait('newer import notice retained', lambda s: 'profile applied in memory' in s['profile'].lower())
        js('File.prototype.arrayBuffer=window.originalProfileRead')
        # A second picker must not overwrite the queued import buffer. While
        # paused, exporting is also refused until the first import is processed.
        js('document.querySelector("[data-factory=AmeBiscuit]")._mod._ame_set_running(0)')
        import_bytes('first.toml', b'[settings]\n"debug.watch"=false\n', 'profile queued')
        import_bytes('second.toml', b'[settings]\n"debug.watch"=true\n', 'could not queue profile')
        status_clear()
        click('[data-profile-export]')
        wait('pending export refused', lambda s: 'could not export profile' in s['profile'].lower())
        js('document.querySelector("[data-factory=AmeBiscuit]")._mod._ame_set_running(1)')
        wait('queued import identified as earlier', lambda s: 'earlier queued profile:' in s['profile'].lower()
             and 'profile applied in memory' in s['profile'].lower())
        assert 'false' in download(), 'second queued file must not replace the first'
        import_bytes('on.toml', b'[settings]\n"debug.watch"=true\n', 'profile applied in memory')
        save()
        assert 'true' in read_file()
        off = b'[settings]\n"debug.watch"=false\n'
        import_bytes('off.toml', off, 'profile applied in memory')
        assert 'false' in download() and 'true' in read_file(), 'import must not save'
        refresh()
        assert 'true' in download(), 'unsaved import must not survive reload'
        import_bytes('off.toml', off, 'profile applied in memory')
        save()
        refresh()
        assert 'false' in download() and 'false' in read_file()
        import_bytes('unknown.toml', b'[settings]\n"debug.watch"=true\nunknown=2\n', 'profile rejected')
        assert 'false' in download(), 'strict failure must not partially apply'
        # Strict rejection must not leave a latent pending edit. Toggle starts
        # from the rejected snapshot's original false, not the rejected true.
        toggle('on')
        assert 'true' in download(), 'rejected profile must not alter pending state'
        toggle('off')
        assert 'false' in download()
        import_bytes('broken.toml', b'[settings]\n"debug.watch"=[', 'profile rejected')
        assert 'false' in download()
        import_bytes('invalid-utf8.toml', b'[settings]\n"debug.watch"=false\n#\xff', 'profile rejected')
        assert 'false' in download()
        import_bytes('large.toml', b'x' * (1048576 + 1), 'larger than 1 mib')
        assert 'false' in download()
        # A sync warning must remain visible while profile notices are shown separately.
        js('document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestMode("fail")')
        click('[data-action="_biscuit_request_watch_save"]')
        wait('sync failure', lambda s: 'sync failed' in s['status'].lower() and s['dirty'])
        import_bytes('on.toml', b'[settings]\n"debug.watch"=true\n', 'profile applied in memory')
        wait('warning retained', lambda s: 'sync failed' in s['status'].lower() and s['dirty'])
        click('[data-action="_biscuit_request_sync_retry"]')
        wait('retry', lambda s: 'Saved to browser storage' in s['status'] and not s['dirty'])
        # An unreadable user file remains protected even after a valid import.
        bad = '[settings]\n"debug.watch"=false\nfuture=2\n'
        js('let m=document.querySelector("[data-factory=AmeBiscuit]")._mod;'
           'm.ameTestSeed("/biscuit-prefs/biscuit-settings.toml",arguments[0])', [bad])
        for _ in range(100):
            done = js('return document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestSeedDone')
            if done is True: break
            if done: raise RuntimeError(('seed failed', done))
            time.sleep(.1)
        else: raise RuntimeError('seed timeout')
        refresh()
        import_bytes('on.toml', b'[settings]\n"debug.watch"=true\n', 'save disabled to protect')
        # Combined #129 sequence: rejected/unknown persisted settings leave
        # save disabled; a valid profile import still changes the session in
        # memory; explicit save is refused; reload preserves the original
        # rejected bytes and still refuses saves.
        assert 'true' in download() and read_file() == bad, \
            'import must change the session without writing through'
        click('[data-action="_biscuit_request_watch_save"]')
        wait('protected save', lambda s: 'settings save failed or is disabled' in s['status'].lower())
        assert read_file() == bad
        assert 'true' in download(), 'refused save must not change the session'
        refresh()
        assert read_file() == bad, 'refused save must preserve original bytes through reload'
        click('[data-action="_biscuit_request_watch_save"]')
        wait('protected save after reload', lambda s: 'settings save failed or is disabled' in s['status'].lower())
        assert read_file() == bad
        print('PASS Biscuit browser profile download/import, strict rejection, explicit save and storage protection', flush=True)
    finally:
        req(base, method='DELETE')
