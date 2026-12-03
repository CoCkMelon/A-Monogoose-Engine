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

Version 1 stores the level identity, checkpoint's stable marker name, car hop
unlock, win flag, fuel and car/human HP, plus a collected flag for each pickup
marker name. On load the level and pools are first rebuilt, then saved flags
are matched by name; no pool handle is saved. A changed or removed marker ID
is not automatically migrated, and unknown pickup fields are lost on a later
rewrite. The saved checkpoint must exist in the current level, otherwise load
fails before modifying game state. Duplicate, absent or overlong marker IDs
refuse save/restore rather than writing ambiguous data. Missing/invalid
individual fields use logged defaults; range-invalid fuel/HP use defaults.

The restore respawns at the checkpoint with reset velocity, wheels, mode,
dialogue, hazards and other transient state; these are intentionally not a
full simulation snapshot. The app serializes its startup restore, logic-thread
save and level reload. File I/O happens after capturing a bounded sim snapshot,
not while the sim spinlock is held. This native example does not fsync, so a
successful write is not a power-loss durability guarantee.

`AME_WITH_SAVE=OFF` leaves the game available without this feature. This F6
and startup path is not enabled for Android or Emscripten; browser
mount/population/sync lifecycle and UI are still to be integrated. The manual
browser probe in `tests/web/` exercises the same game sim and adapter (with
render/audio stubbed), not the full game application.

## One settings binding

When the native desktop build has `AME_WITH_SETTINGS` and `APP_DEBUG_DRAW`
enabled, **F7** toggles the debug-watch text panel live and **F8** explicitly
saves the applied value to `biscuit-settings.toml` under the same pref path.
The setting is `debug.watch`, a single supported live boolean with an embedded
TOML definition and a true default. It controls the watch panel, not the
separate debug geometry, HUD, audio, renderer depth, or any other feature.

Startup explicitly initializes the renderer's default, binds the live row,
loads user values, applies them, then publishes a boolean to the render thread.
The settings object is used by the logic thread after startup; the renderer
reads only an atomic boolean. There is no automatic write on F7 or quit. If a
whole file is unreadable or any field is skipped (unknown or invalid), valid
values may still be used, but F8 is disabled for the run so a rewrite cannot
prune the original data. The setting can still be toggled temporarily.
Failed writes do not deliberately alter the previous file. A stale temp is not
overwritten or automatically removed and normally does not block retry. If all
candidate names collide, the owner must resolve the cause before retrying.
Native sync is not fsync.

`AME_WITH_SETTINGS=OFF` leaves the game available without these controls; if
`APP_DEBUG_DRAW=0` the watch setting is not exposed. Android and Emscripten
app wiring, settings UI, additional rows and browser mount/sync orchestration
remain separate work. The browser adapter probe under `tests/web/` exercises
IDBFS with the same one-setting adapter, not the full game app.
