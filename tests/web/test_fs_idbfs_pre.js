var Module = typeof Module !== 'undefined' ? Module : {};
Module.preRun = Module.preRun || [];
Module.preRun.push(function() {
  addRunDependency('idbfs-populate');
  try {
    FS.mkdir('/prefs');
    FS.mount(IDBFS, {}, '/prefs');
    FS.syncfs(true, function(err) {
      if (err) { Module.ameFsPreloadError = true; document.title = 'PRELOAD_ERROR: ' + err; }
      removeRunDependency('idbfs-populate');
    });
  } catch (e) {
    Module.ameFsPreloadError = true;
    document.title = 'PRELOAD_ERROR: ' + e;
    removeRunDependency('idbfs-populate');
  }
});
