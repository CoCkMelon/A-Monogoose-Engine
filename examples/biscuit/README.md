# Biscuit Fuel save example

With the optional `save` component enabled, the native desktop example loads
`biscuit-progress.toml` after a fresh course reset and saves on **F6**. Status
and failures are reported in the engine log; there is no save menu. The file
is under the `ame_fs` preference path (`AME_PREF_PATH` if set, otherwise the
current directory in this bootstrap). Saving is explicit, not automatic on
quit. If startup finds an unreadable, incompatible or newer save, the example
continues with a new game but disables F6 for that run to avoid silently
replacing the file. Preserve or move the file before deciding how to recover.
An abandoned `.tmp` is never overwritten; its owner must remove it.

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
