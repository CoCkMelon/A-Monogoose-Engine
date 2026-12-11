"""Full Biscuit + IDBFS probe. Requires the --instrument test bundle.

Run against a disposable origin and a fresh ChromeDriver profile. The test
creates and intentionally corrupts test saves; never point at player storage.
"""
import urllib.request,json,time,os
root=os.environ.get('AME_TEST_DRIVER_URL', 'http://127.0.0.1:9515')
app=os.environ.get('AME_TEST_APP_URL', 'http://127.0.0.1:8765')
def req(p,data=None,method=None):
 b=None if data is None else json.dumps(data).encode();r=urllib.request.Request(root+p,data=b,headers={'Content-Type':'application/json'},method=method)
 with urllib.request.urlopen(r,timeout=60) as f:return json.load(f)['value']
s=req('/session',{'capabilities':{'alwaysMatch':{'browserName':'chrome','goog:chromeOptions':{'args':['--headless=new','--no-sandbox','--disable-dev-shm-usage','--enable-webgl','--use-gl=angle','--use-angle=swiftshader','--enable-unsafe-swiftshader','--window-size=1280,900']},'goog:loggingPrefs':{'browser':'ALL'}}}});sid=s['sessionId']; base='/session/'+sid
print('session',sid,flush=True)
def js(s,args=[]):return req(base+'/execute/sync',{'script':s,'args':args})
def status():return js('let c=document.querySelector("[data-factory=AmeBiscuit]");return {status:c.querySelector(".st").textContent, ready:!!c._mod, disabled:c.querySelector("[data-action]").disabled, dirty:!!(c._mod&&c._mod.ameBiscuitDirty), syncs:c._mod ? c._mod.ameTestSyncCallbacks : 0}')
def wait(label,pred,timeout=35):
 deadline=time.monotonic()+timeout
 while time.monotonic()<deadline:
  v=status()
  if pred(v): print(label,v,flush=True);return v
  time.sleep(.2)
 raise RuntimeError((label,v))
def start():
 js('let c=document.querySelector("[data-factory=AmeBiscuit]");c.scrollIntoView();c.querySelector("button").click()')
 wait('started',lambda v:v['ready'] and not v['disabled'])
 assert js('return typeof document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestMode === "function"'), 'instrumented bundle required'
def count():return status()['syncs']
def wait_log(message,timeout=35):
 deadline=time.monotonic()+timeout
 seen=[]
 while time.monotonic()<deadline:
  entries=req(base+'/se/log',{'type':'browser'})
  seen+=entries
  if message in json.dumps(entries):return
  time.sleep(.2)
 raise RuntimeError('missing browser log: '+message+'; log held '+json.dumps(seen))
def click(which):js('document.querySelector("[data-action="+arguments[0]+"]").click()',['_biscuit_request_'+which])
def mode(x):js('document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestMode(arguments[0])',[x])
def read(p):return js('return document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestRead(arguments[0])',[p])
def seed(p,data):
 js('document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestSeed(arguments[0],arguments[1])',[p,data]);
 for _ in range(100):
  done=js('return document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestSeedDone')
  if done is True:return
  if done:raise RuntimeError(('seed error',done))
  time.sleep(.1)
 raise RuntimeError('seed timeout')
def refresh():req(base+'/refresh',{});start()
try:
 req(base+'/url',{'url':app+'/index.html'});start()
 click('watch_toggle');time.sleep(.4);n=count();click('watch_save');wait('watch save synced',lambda v:v['syncs']>n and 'Saved to browser storage' in v['status'] and not v['dirty'])
 wp='/biscuit-prefs/biscuit-settings.toml'; pp='/biscuit-prefs/biscuit-progress.toml'; assert 'false' in read(wp)
 n=count();click('save');wait('progress sync',lambda v:v['syncs']>n and 'Saved to browser storage' in v['status'] and not v['dirty']); original=read(pp);assert 'content_revision' in original
 refresh();assert 'false' in read(wp) and read(pp)==original; print('reload restored exact saved files',flush=True)
 logs=req(base+'/se/log',{'type':'browser'}); text=json.dumps(logs); assert 'progress restored; F6 saves' in text and 'watch setting restored' in text
 click('watch_toggle');time.sleep(.4); mode('fail');n=count();click('save');wait('injected sync failure',lambda v:v['syncs']>n and 'sync failed' in v['status'].lower() and v['dirty'])
 assert js('let e=new Event("beforeunload",{cancelable:true});window.dispatchEvent(e);return e.defaultPrevented')
 req(base+'/se/log',{'type':'browser'});click('watch_save');wait_log('browser storage is not ready for another write');wait('write blocked after failure',lambda v:'sync failed' in v['status'].lower() and v['dirty']);assert 'false' in read(wp)
 mode('hold');n=count();click('sync_retry');wait('retry pending',lambda v:'Retrying' in v['status'] and v['dirty']);click('watch_save');wait('write blocked while busy',lambda v:'progress' in v['status'].lower() and v['dirty']);assert 'false' in read(wp)
 js('document.querySelector("[data-factory=AmeBiscuit]")._mod.ameTestRelease()');wait('retry synced',lambda v:v['syncs']>n and 'Saved to browser storage' in v['status'] and not v['dirty']); n=count();click('watch_save');wait('new setting synced',lambda v:v['syncs']>n and 'Saved to browser storage' in v['status'] and not v['dirty']);assert 'true' in read(wp)
 first=req(base+'/window');new=req(base+'/window/new',{'type':'tab'});req(base+'/window',{'handle':new['handle']});req(base+'/url',{'url':app+'/index.html'});js('let c=document.querySelector("[data-factory=AmeBiscuit]");c.scrollIntoView();c.querySelector("button").click()');wait('second tab blocked',lambda v:'already open' in v['status'].lower() and not v['ready']);req(base+'/window',method='DELETE');req(base+'/window',{'handle':first});
 bad=original+'"C_future" = true\n';seed(pp,bad);refresh();assert read(pp)==bad;wait('unknown file protected on startup',lambda v:'progress save disabled' in v['status'].lower());req(base+'/se/log',{'type':'browser'});click('save');wait_log('save disabled after restore failure');wait('unknown file protected on attempted save',lambda v:'progress save disabled' in v['status'].lower());assert read(pp)==bad
 req(base+'/url',{'url':app+'/index.html?failPopulate=1'});js('let c=document.querySelector("[data-factory=AmeBiscuit]");c.scrollIntoView();c.querySelector("button").click()');wait('population failure refused',lambda v:'could not load browser storage' in v['status'].lower() and not v['ready'] and v['disabled'])
 req(base+'/url',{'url':app+'/index.html'});js('Object.defineProperty(navigator,"locks",{value:undefined});let c=document.querySelector("[data-factory=AmeBiscuit]");c.scrollIntoView();c.querySelector("button").click()');wait('missing lock refused',lambda v:'web locks api' in v['status'].lower() and not v['ready'] and v['disabled'])
 req(base+'/url',{'url':app+'/index.html'});start();assert read(pp)==bad
 # Settings screen (settings.txt): F10 modal over the data-driven catalog.
 def key(code):
  for t in ('keydown','keyup'):
   js('let c=document.querySelector("canvas")||document;let e=new KeyboardEvent(arguments[1],{key:arguments[0],code:arguments[0],bubbles:true});c.dispatchEvent(e)', [code, t])
   time.sleep(.12)
 req(base+'/se/log',{'type':'browser'}); key('F10'); wait_log('settings screen open')
 key('ArrowDown'); key('ArrowRight'); key('Enter'); wait_log('settings applied')
 n=count(); key('F8'); wait('settings screen save synced', lambda v: v['syncs']>n and 'Saved to browser storage' in v['status'] and not v['dirty'])
 saved=read(wp); assert '"audio.master_volume" = 85' in saved, saved
 key('F10'); wait_log('settings screen closed')
 print('PASS full app reload, sync failure/retry, busy serialization, tab lock, preload and unknown-file protection, and the data-driven settings screen',flush=True)
finally:
 print('BROWSER LOG',json.dumps(req(base+'/se/log',{'type':'browser'})),flush=True)
 req(base,None,'DELETE')
