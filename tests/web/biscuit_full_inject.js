/* Test-only hooks, excluded from the production web bundle. */
var Module = typeof Module !== 'undefined' ? Module : {};
Module.preRun = Module.preRun || [];
Module.preRun.push(function () {
  var original = FS.syncfs.bind(FS), mode = '', held = null;
  Module.ameTestMode = function (next) { mode = next; };
  Module.ameTestRelease = function () {
    if (!held) throw new Error('no held sync');
    var cb = held; held = null;
    original(false, cb);
  };
  Module.ameTestRead = function (path) { return FS.readFile(path, {encoding: 'utf8'}); };
  Module.ameTestSeed = function (path, contents) {
    FS.writeFile(path, contents);
    Module.ameTestSeedDone = false;
    original(false, function (err) { Module.ameTestSeedDone = err ? String(err) : true; });
  };
  FS.syncfs = function (populate, cb) {
    if (populate && new URLSearchParams(location.search).has('failPopulate')) {
      setTimeout(function () { cb(new Error('injected population failure')); }, 0);
      return;
    }
    if (!populate && mode === 'fail') {
      mode = '';
      setTimeout(function () { cb(new Error('injected test sync failure')); }, 0);
      return;
    }
    if (!populate && mode === 'hold') { mode = ''; held = cb; return; }
    return original(populate, cb);
  };
});
