# unity.h — an alias skin for the public C API

`#include <ame/unity.h>` and the lifecycle reads like Unity's, while the engine
keeps its own symbols. **Nothing here is a wrapper**: every name is an `#define`
to the real symbol, so there is no extra call, no extra branch, no ABI change,
and debuggers, stack traces and `tools/tier_gate.sh` still see the engine's names.

```c
#include <ame/ame_all.h>
#include <ame/prefab.h>     /* prefabs are not in ame_all - they are opt-in */
#include <ame/unity.h>

int  Awake(void)               { /* ... */ return 0; }        /* app_init    */
ame_loop_desc Setup(void)      { return ame_loop_defaults(); } /* app_loop    */
int  FixedUpdate(float dt)     { /* ... */ return 0; }        /* app_fixed   */
int  OnRender(void)            { /* ... */ return 0; }        /* app_render  */
void OnResize(int w, int h)    { /* ... */ }                  /* app_resize  */
void OnDestroy(void)           { /* ... */ }                  /* app_quit    */
```

## Why an alias header and not a rename

Measured across the 27 public headers: **365 snake_case identifiers, 0
camelCase**. A rename is therefore a whole-repo change that also has to touch
`tools/api_counts.sh` (its needles are literal strings like `camera_ortho2d`)
and `tools/tier_gate.sh` (deterministic source analysis), and it breaks every
open PR and every agent sandbox mid-session.

An alias set costs nothing, is fully reversible, and answers the only question
worth asking: *do Unity-shaped names actually make call sites shorter?* If they
do, promote them in a real migration with a tier gate. If they do not, nobody
paid for a 365-identifier diff.

## What is deliberately absent

`docs/components.txt` (recorded boundary, 2026-11-18) allows *"Unity-like FILE
organization"* and refuses the rest:

> no per-entity vtable, no virtual Awake/Start/Update/LateUpdate
> DATA + EXPLICIT TABLES, never OBJECTS + VIRTUAL DISPATCH

So this header aliases the **app** hooks, which the engine calls, and nothing
that would imply a component object with its own virtual lifecycle. There is a
second, mechanical reason: behaviour tables keep their own lowercase
`.init` / `.update` / `.draw` struct members, and a capitalised alias cannot
collide with a member name.

Also absent on purpose: `GetComponent`, `Destroy`, `Find` and friends. Runtime
type lookup is banned by `principles.txt` CORE IDEA 2 and measured by
`tools/tier_gate.sh`.

## Rules

- Do not declare both spellings in one file. The macro would rewrite the
  engine's own declaration into a second definition.
- `AME_UNITY_STRICT` makes the lowercase lifecycle spellings a compile error, so
  a project can forbid mixing. Per-project choice, not an engine default.
- `Awake` and `OnDestroy` are the only lifecycle aliases that are *not* renamed
  by Unity (Unity uses `Awake`/`OnDestroy`; the C# side is `_ready`-ish
  elsewhere). They are chosen to read naturally, not to match Unity exactly —
  `Start` and `LateUpdate` are deliberately NOT aliased, because the engine has
  no second init phase and no late-update phase, and inventing aliases for
  phases that do not exist would be the facade `principles.txt` bans.

## Verify

```sh
sh tools/unity_alias/check.sh      # exit 0 = pure rename
```

The check links a translation unit that defines hooks under the Unity names and
asserts: the engine's symbols are what appears in the object, the Unity names
appear in **no** symbol table, and both spellings of `app_init` yield the same
function pointer.
