/* ame-next — OPTIONAL Unity-style aliases for the public C API.
 *
 * WHY THIS FILE EXISTS
 *   The engine's names are snake_case and module-prefixed (365 identifiers,
 *   0 camelCase, measured across include/ame/). Unity's are capitalised and
 *   unprefixed. Some people write faster against the second set. Rather than
 *   rename 365 identifiers and break every open PR to find out whether that is
 *   true, this header lets the SKIN change while the SYMBOLS do not.
 *
 *   Nothing here is a wrapper. Every name is an #define to the real symbol, so
 *   there is no extra call, no extra branch, no ABI change, and debuggers,
 *   stack traces and tools/tier_gate.sh all still see the engine's own names.
 *
 * WHAT IS DELIBERATELY ABSENT
 *   docs/components.txt (recorded boundary, 2026-11-18) permits "Unity-like FILE
 *   organization" and explicitly refuses the rest:
 *     "no per-entity vtable, no virtual Awake/Start/Update/LateUpdate"
 *     "DATA + EXPLICIT TABLES, never OBJECTS + VIRTUAL DISPATCH"
 *   So this header aliases the APP lifecycle hooks (app_init/app_fixed/...),
 *   which the engine calls, and NOTHING that would imply a component object
 *   with its own virtual lifecycle. Behaviour tables keep their own lowercase
 *   .init/.update/.draw fields: those are struct MEMBERS, and a capitalised
 *   alias cannot collide with them, which is a second reason to keep the Unity
 *   vocabulary at app level and nowhere else.
 *   Also absent on purpose: GetComponent/Destroy/Find and friends. Runtime type
 *   lookup is banned by principles.txt CORE IDEA 2 and measured by
 *   tools/tier_gate.sh.
 *
 * USAGE
 *   #include <ame/ame_all.h>
 *   #include <ame/ame_unity.h>      // opt in; nothing else changes
 *
 *   int Awake(void)               { ... return 0; }   // = app_init
 *   ame_loop_desc Setup(void)     { return ame_loop_defaults(); }  // = app_loop
 *   int FixedUpdate(float dt)     { ... }             // = app_fixed
 *   int Update(float dt)          { ... }             // = app_step
 *   int OnRender(void)            { ... }             // = app_render
 *   void OnResize(int w, int h)   { ... }             // = app_resize
 *   int OnEvent(const ame_ev *e)  { ... }             // = app_event
 *   void OnDestroy(void)          { ... }             // = app_quit
 *
 *   The engine still calls app_init / app_fixed / ..., and this header makes
 *   those the same functions. Do not declare both spellings in one file: the
 *   macro would rewrite the engine's declaration into a second definition.
 *
 * OPT-IN BY CONSTRUCTION
 *   Editor completion lists show these names once the header is included, so
 *   teams that dislike them never see them. A project that wants the Unity
 *   vocabulary to be mandatory can define AME_UNITY_STRICT before this header to
 *   turn the lowercase spellings into compile errors; that is a per-project
 *   choice, not an engine default.
 */
#ifndef AME_UNITY_H
#define AME_UNITY_H

#ifdef __cplusplus
extern "C" {
#endif

/* ---- app lifecycle (implemented by the game, called by the engine) ------- */
/* Awake        = app_init     run once, before the loop; non-zero fails boot */
/* Setup        = app_loop     REQUIRED: declare FIXED vs VARIABLE, and the hz */
/* FixedUpdate  = app_fixed    MODE FIXED only; dt is always exactly 1/hz     */
/* Update       = app_step     MODE VARIABLE only; dt is the measured frame   */
/* OnRender     = app_render   MAIN thread, build + submit one frame         */
/* OnResize     = app_resize   main thread; mandatory if a camera is installed */
/* OnEvent      = app_event    return 1 when the event was consumed          */
/* OnDestroy    = app_quit     shutdown                                      */
#define Awake        app_init
#define Setup        app_loop
#define FixedUpdate  app_fixed
#define Update       app_step
#define OnRender     app_render
#define OnResize     app_resize
#define OnEvent      app_event
#define OnDestroy    app_quit

/* ---- loop and platform services ----------------------------------------- */
#define TimeScale        ame_loop_set_scale     /* 0 pauses; scales STEP COUNT, never a step's dt */
#define FixedDeltaTime   ame_loop_fixed_dt      /* 1/hz under FIXED, 0.0 under VARIABLE */
#define DroppedSteps     ame_loop_dropped_steps /* steps the overload gate discarded */
#define SimTime          ame_sim_time           /* scaled sim clock; 0 while paused */
#define TimeNow          ame_time_seconds       /* WALL clock, unaffected by scale */
#define RequestQuit      ame_request_quit
#define CursorVisible    ame_cursor_visible

/* ---- input ------------------------------------------------------------- */
#define BindKey      in_bind_key
#define BindButton   in_bind_button
#define Held         in_held        /* action down now */
#define Pressed      in_pressed     /* went down this fixed step, exactly one */
#define Released     in_released    /* went up this fixed step */
#define Axis         in_axis
#define MousePosition in_mouse_pos
#define KeyDown      in_key_down_raw
#define MouseDown    in_mouse_button_raw

/* ---- render ------------------------------------------------------------ */
#define InitRenderer   rp_init
#define ShutdownRenderer rp_shutdown
#define Viewport       rp_viewport
#define SetCamera      rp_set_camera
#define BeginFrame     rp_begin_frame
#define EndFrame       rp_end_frame

/* ---- prefabs (Unity's Instantiate, without the ECS) --------------------- */
/* prefab.h: a name (or name PREFIX) maps to a builder that returns a handle
 * into a pool THE GAME OWNs. Resolution happens ONCE at load. */
#define RegisterPrefab       ame_prefab_register
#define RegisterPrefabPrefix ame_prefab_register_prefix
#define SpawnPrefab          ame_prefab_spawn
#define FindPrefabMatch      ame_prefab_match
#define ResetPrefabs         ame_prefab_reset

/* ---- math -------------------------------------------------------------- */
/* Unity's Vector2/3 map to value types here; the trailing underscore is the
 * constructor (ame_v3_(x,y,z) ~ new Vector3(x,y,z)). */
#define Vector2        ame_v2
#define Vector3        ame_v3
#define Quaternion     ame_quat
#define Matrix4        ame_m4
#define MakeVector2    ame_v2_
#define MakeVector3    ame_v3_
#define MakeQuaternion ame_quat_

/* ---- errors ------------------------------------------------------------ */
#define LogLastError   ame_log_last_error
#define LastError      ame_last_error
#define ClearError     ame_clear_error
#define Log            ame_log

#ifdef AME_UNITY_STRICT
/* Per-project opt-in: make the engine's own spellings an error, so a file that
 * includes this header cannot quietly mix vocabularies. */
#  define app_init    AME_UNITY_STRICT_VIOLATION_use_Awake_instead
#  define app_loop    AME_UNITY_STRICT_VIOLATION_use_Setup_instead
#  define app_fixed   AME_UNITY_STRICT_VIOLATION_use_FixedUpdate_instead
#  define app_step    AME_UNITY_STRICT_VIOLATION_use_Update_instead
#  define app_render  AME_UNITY_STRICT_VIOLATION_use_OnRender_instead
#  define app_resize  AME_UNITY_STRICT_VIOLATION_use_OnResize_instead
#  define app_event   AME_UNITY_STRICT_VIOLATION_use_OnEvent_instead
#  define app_quit    AME_UNITY_STRICT_VIOLATION_use_OnDestroy_instead
#endif

#ifdef __cplusplus
}
#endif

#endif /* AME_UNITY_H */
