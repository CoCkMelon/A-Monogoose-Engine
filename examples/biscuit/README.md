# Biscuit Fuel save example

With the optional `save` component enabled, the native desktop example loads
`biscuit-progress.toml` after a fresh course reset and saves on **F6**. Status
and failures are reported in the engine log; there is no save menu. The file
is under the `ame_fs` preference path (`AME_PREF_PATH` if set, otherwise the
current directory in this bootstrap). Saving is explicit, not automatic on
quit. If startup finds an unreadable, incompatible or newer save, the example
continues with a new game but disables F6 for that run to avoid silently
replacing the file. Preserve or move the file before deciding how to recover.
Abandoned temp files, including older `.tmp` files, are never overwritten;
they do not block a new save unless the bounded temp-name attempts all collide.
Their owner may clean them up when no writer is active.

`assets/level/biscuit.json` now gives every marker an explicit unique `id`.
The generator requires it (including for older authoring inputs), validates the
kind prefix, ASCII spelling and 63-character limit, and emits the same name
into OBJ and baked markers. Keep IDs unchanged when inserting or reordering
markers; renaming/removing one is a schema/content migration decision.

## The level load chain

Biscuit is the same marker chain described in `docs/levels.txt` (SOURCES
OF TRUTH, MARKERS AND SPAWNS) running in a real game: the JSON authoring
source bakes to OBJ + generated C, `bf_level_obj_path()` resolves the
dev-path mesh, the `bf_level_*_id` symbols are the generated identity
header, and the six prefab registries are the game side of the fence.
For the chain as one small runnable example - including the failure
output a bad export produces - see `examples/authoring_pipeline/`.

Schema version 2 stores the level identity, a separate content revision,
a canonical marker-ID manifest, checkpoint's stable marker name, car hop
unlock, win flag, fuel and car/human HP, plus a collected flag for each pickup
marker name. On load the level and pools are first rebuilt, then saved flags
are matched by name; no pool handle is saved. The currently supported content
revision is 1. The serialization version is bumped to 2 so older v1 readers
refuse new files rather than silently dropping compatibility fields. Schema v1
files from the earlier draft are a named legacy case and are **rejected**,
not assumed current; v2 files missing revision or manifest are also rejected.
Other unrecognized revisions are rejected too. No legacy or other migrations,
aliases, or fallback checkpoints are implemented yet. A rejected restore
leaves the freshly reset state unchanged and disables F6 for that run.

The manifest is the exact sorted, length-prefixed list of checkpoint and
pickup IDs captured from the loaded course. Reordering those markers is safe;
adding, removing, or renaming one changes the manifest and rejects the save,
even if someone forgot to bump the revision. An addition is **not** silently
accepted with default values. A future explicit migration must define defaults,
aliases, collision and removed-marker handling before accepting a transition.
The checkpoint ID must also exist in the current level. The content revision
is manually maintained: authors must bump it for incompatible semantic or
content changes (including reusing an ID for a different object, changes not
represented by the marker list, or a revised interpretation of a pickup).
Never reuse IDs for different objects. The manifest is not a hash of the whole
level or a tamper/security check. Content-version and migration policy remain
a review proposal.

Before committing a restore, the app rejects unrecognized top-level keys,
unknown keys in the reserved save header, game section or pickup section,
and names containing embedded NUL. Missing or wrong-type expected fields also
reject instead of being silently defaulted, including nested tables substituted
for scalar fields. Startup then leaves F6 disabled to protect the original.
Fuel, car HP and human HP must each be finite and within the inclusive range
from zero to the freshly reset course's corresponding maximum. Wrong-type,
non-finite or out-of-range values reject the whole restore; F6 remains disabled
for the run and the original file is not intentionally rewritten. Range checks
happen before narrowing from TOML double to game float; valid in-range doubles
may still round when represented as floats. This is not a byte-preserving
editor, security boundary, or general unknown-field preservation mechanism. Duplicate, absent or overlong
marker IDs refuse save/restore rather than writing ambiguous data.

The restore respawns at the checkpoint with reset velocity, wheels, mode,
dialogue, hazards and other transient state; these are intentionally not a
full simulation snapshot. The app serializes its startup restore, logic-thread
save and level reload. File I/O happens after capturing a bounded sim snapshot,
not while the sim spinlock is held. This native example does not fsync, so a
successful write is not a power-loss durability guarantee.

`AME_WITH_SAVE=OFF` leaves the native game available without this feature.
The Android app does not yet wire the save path. The separate Emscripten site
build enables it; see Browser storage below.

## One settings binding

When the native desktop build has `AME_WITH_SETTINGS` and `APP_DEBUG_DRAW`
enabled, **F7** toggles the debug-watch text panel live, **F9** resets it to
its declared default, and **F8** explicitly saves the applied value to `biscuit-settings.toml` under the same pref path.
The setting is `debug.watch`, a single supported live boolean with an embedded
TOML definition and a true default. It controls the watch panel, not the
separate debug geometry, HUD, audio, renderer depth, or any other feature.

Startup explicitly initializes the renderer's default, binds the live row,
loads user values, applies them, then publishes a boolean to the render thread.
The settings object is used by the logic thread after startup; the renderer
reads only an atomic boolean. There is no automatic write on F7, F9 or quit. If a
whole file is unreadable or any field is skipped (unknown or invalid), valid
values may still be used, but F8 is disabled for the run so a rewrite cannot
prune the original data. The setting can still be toggled temporarily.
Failed writes do not deliberately alter the previous file. A stale temp is not
overwritten or automatically removed and normally does not block retry. If all
candidate names collide, the owner must resolve the cause before retrying.
Native sync is not fsync.

`AME_WITH_SETTINGS=OFF` leaves the game available without these controls; if
`APP_DEBUG_DRAW=0` the watch setting is not exposed. Android app wiring,
broader settings UI and additional rows remain separate work.

## Browser settings profile

The Biscuit card offers **Export profile** and **Import profile** for the one
`debug.watch` setting. Export requests a TOML download of applied settings;
browser download permissions and the user's chosen destination still apply.
Import accepts a local file up to 1 MiB and rejects malformed, unknown, invalid
or unavailable fields as a whole. A valid profile changes the live watch in
memory; it does not write or sync storage. Use **Save setting** / F8 explicitly
to keep it. If the existing settings file was protected after a load failure,
import still affects the current session but cannot re-enable saving. Profile
messages are separate from browser-sync warnings. Imports queue for the game
loop and wait while the game is paused or off-screen. This is not a named
profile manager or a general settings screen.

## Browser storage

`web/build.sh` builds Biscuit with the save and debug-watch settings enabled.
Use F6/F7/F8/F9 or the matching buttons beneath the canvas. Startup acquires an
exclusive Web Lock and populates an app-owned IDBFS mount before reading;
a secure context and Web Locks are required. Another Biscuit tab is refused
rather than racing the first writer. Browser storage is local to this origin
and profile; it can be denied, cleared or evicted by the browser.

Each explicit save starts asynchronous IDBFS synchronization. Wait for the
visible success message before closing the tab. When sync fails, further
writes and in-app quit are blocked; use Retry storage sync and wait for success.
The page requests a browser warning on navigation while data is unsynchronized,
but browsers may suppress such warnings or terminate without warning. An
unreadable or incompatible file disables the corresponding save for that run
rather than intentionally replacing it. There is no progress-save backup/export
UI or power-loss persistence guarantee. Adapter and full-app browser probes are
described in `tests/web/README.txt`.
