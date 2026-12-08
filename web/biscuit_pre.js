/* Biscuit-only IDBFS bootstrap. Fail closed if population or the cross-tab
 * writer lock is unavailable. Hold the lock until app shutdown/page close. */
var Module = typeof Module !== 'undefined' ? Module : {};
Module.preRun = Module.preRun || [];
window.addEventListener('beforeunload', function (event) {
  if (Module.ameBiscuitDirty) {
    event.preventDefault();
    event.returnValue = '';
    // The dialog this raises can be CANCELLED - and if the user stays, the
    // app must still be alive. SDL's main-callback glue force-quits on the
    // beforeunload TERMINATING event (SDL_sysmain_callbacks.c), so the event
    // must not reach it while we are blocking the close: a cancelled close
    // is not a close. (An uncancelled close unloads the page regardless;
    // the browser releases the Web Lock itself.)
    event.stopImmediatePropagation();
  }
});
Module.preRun.push(function () {
  addRunDependency('biscuit-storage');
  var finished = false;
  function finish(error) {
    if (finished) return;
    finished = true;
    Module.ameBiscuitStorageReady = !error;
    Module.ameBiscuitStorageError = error || null;
    if (error && typeof Module.ameBiscuitStatus === 'function')
      Module.ameBiscuitStatus(error);
    removeRunDependency('biscuit-storage');
  }
  if (!navigator.locks || !navigator.locks.request) {
    finish('Browser storage needs the Web Locks API in a secure context.');
    return;
  }
  try {
    navigator.locks.request('ame-biscuit-persistence-v1', {mode: 'exclusive', ifAvailable: true},
      function (lock) {
        if (!lock) { finish('Biscuit is already open in another tab.'); return; }
        return new Promise(function (release) {
          Module.ameBiscuitRelease = release;
          try {
            FS.mkdir('/biscuit-prefs');
            FS.mount(IDBFS, {}, '/biscuit-prefs');
            FS.syncfs(true, function (err) {
              if (err) {
                finish('Could not load browser storage: ' + err);
                Module.ameBiscuitRelease = null;
                release();
              } else finish(null);
            });
          } catch (e) {
            finish('Could not mount browser storage: ' + e);
            Module.ameBiscuitRelease = null;
            release();
          }
        });
      }).catch(function (error) { finish('Could not acquire browser storage lock: ' + error); });
  } catch (e) { finish('Could not acquire browser storage lock: ' + e); }
});

/* Profile byte exchange stays within the WASM module: no filesystem or
 * persistence operation occurs. The C side limits the buffer and serializes
 * imports on the app's fixed step. Never retain HEAPU8 across memory growth. */
Module.ameProfileImportBytes = function (bytes) {
  if (!(bytes instanceof Uint8Array) || bytes.length > 1048576) return false;
  var p = Module._biscuit_profile_buffer && Module._biscuit_profile_buffer();
  if (!p || typeof Module._biscuit_profile_import !== 'function') return false;
  HEAPU8.set(bytes, p);
  return Module._biscuit_profile_import(bytes.length) === 1;
};
Module.ameProfileExportBytes = function () {
  if (typeof Module._biscuit_profile_export !== 'function' ||
      typeof Module._biscuit_profile_buffer !== 'function') return null;
  var n = Module._biscuit_profile_export();
  var p = Module._biscuit_profile_buffer();
  if (n < 0 || n > 1048576 || !p) return null;
  return HEAPU8.slice(p, p + n);
};
