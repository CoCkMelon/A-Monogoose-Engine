/* Biscuit-only IDBFS bootstrap. Fail closed if population or the cross-tab
 * writer lock is unavailable. Hold the lock until app shutdown/page close. */
var Module = typeof Module !== 'undefined' ? Module : {};
Module.preRun = Module.preRun || [];
window.addEventListener('beforeunload', function (event) {
  if (Module.ameBiscuitDirty) {
    event.preventDefault();
    event.returnValue = '';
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
