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
Known, finite but out-of-range fuel/HP values still use logged defaults and may
be rewritten; this is not a byte-preserving editor, security boundary, or
general unknown-field preservation mechanism. Duplicate, absent or overlong
marker IDs refuse save/restore rather than writing ambiguous data.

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
