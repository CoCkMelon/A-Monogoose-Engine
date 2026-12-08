/* authoring_pipeline — THE REFERENCE for the marker authoring chain
 * (issue #223): .obj (DCC export) -> marker tier -> prefab registry ->
 * sidecar tunables, with the FAILURE output on screen. Small enough to
 * read in one sitting; no gameplay, no physics, no editor.
 *
 * The load path is the star. It demonstrates the shipped checks in the
 * order a loader runs them, and never re-derives a convention locally
 * (the owner note on #223):
 *
 *   GATE 1  ame_prefab_validate_name/_names()  the #221 name grammar +
 *           duplicated stable ids. Names carry IDENTITY only.
 *   GATE 2  ame_prefab_preflight()             the #219 resolve +
 *           validator pass - nothing mutates, so a bad tier leaves no
 *           half-built level.
 *   GATE 3  ame_prefab_spawn()                 the #218 diagnostics -
 *           every refusal names the offending string.
 *
 * Run it, read the two reports, then run it under the shot policy to
 * keep the failure output (README.md step 4):
 *
 *   AME_SHOT_PPM=pipeline_fail.ppm AME_SHOT_FRAMES=8 ./authoring_pipeline
 *
 * The report is also on STDERR at init: the capture harness SIGKILLs
 * the app after the write, and stdout is block-buffered when piped
 * (line_draw measured exactly that).
 */
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/mesh.h>
#include <ame/obj.h>
#include <ame/prefab.h>
#include <ame/render.h>
#include <ame/text.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "scene_ids.h"
#include "scene_vars.h"

/* the fixtures live with the SOURCE (CMake passes AME_PIPELINE_DIR) */
#define OBJ(name) AME_PIPELINE_DIR "/" name

#define REP_MAX 40
#define REP_W 78

static char g_rep[REP_MAX][REP_W];
static int g_nrep;

static void say(const char *fmt, ...)
{
    if (g_nrep >= REP_MAX)
        return;
    char full[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(full, sizeof full, fmt, ap);
    va_end(ap);
    snprintf(g_rep[g_nrep], REP_W, "%.*s", REP_W - 1, full);
    fprintf(stderr, "  %s\n", full); /* FULL line; the screen cuts at 78 */
    g_nrep++;
}

/* --- the game's pools (the "no gameplay" minimum) ----------------------- */

static int g_spawned;
static int g_players; /* the one-player rule the P_ validator enforces */
static float g_tun_seen; /* proves the SIDECAR value reached the builder */

static ame_handle mk_player(void *u, const char *n, const float p[3], float a)
{
    (void)u; (void)n; (void)p; (void)a;
    g_players++;
    g_spawned++;
    return (ame_handle){ .idx = 1, .gen = 1 };
}

static ame_handle mk_spawn(void *u, const char *n, const float p[3], float a)
{
    (void)u; (void)n; (void)p; (void)a;
    g_spawned++;
    return (ame_handle){ .idx = 2, .gen = 1 };
}

static ame_handle mk_cookie(void *u, const char *n, const float p[3], float a)
{
    (void)u; (void)p; (void)a;
    /* THE SIDECAR PATTERN: the tunable is looked up by IDENTITY at load
     * time (scene_vars.h, generated from pipeline_vars.toml) - the name
     * never carries the number (levels.txt MARKERS; the jam's "Fuel120"
     * move is what the #221 grammar makes impossible). */
    for (int i = 0; i < SCENE_ID_COUNT; i++)
        if (strcmp(scene_id_names[i], n) == 0)
            g_tun_seen += scene_vars[i];
    g_spawned++;
    return (ame_handle){ .idx = 3, .gen = 1 };
}

static ame_handle mk_enemy(void *u, const char *n, const float p[3], float a)
{
    (void)u; (void)n; (void)p; (void)a;
    g_spawned++;
    return (ame_handle){ .idx = 4, .gen = 1 };
}

/* THE ONE-PLAYER RULE as a validator (#219): a pure "would you accept?"
 * at the door. It RESERVATES the slot on accept - its own tiny state,
 * reset per tier pass - so a tier with two players is refused in the
 * pre-flight, before any builder ran. The refusal message names the
 * rule, so the engine's fallback diagnostic never has to. */
static int v_one_player(void *u, const char *n, const float p[3], float a)
{
    (void)n; (void)p; (void)a;
    int *reserved = (int *)u;
    if (*reserved >= 1) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "P_ validator: a player was already accepted in this "
                       "tier (one player per level)");
        return -1;
    }
    (*reserved)++;
    return 0;
}

static int g_reserve_players; /* the reservation the validator above uses */

/* --- THE REFERENCE LOADER ---------------------------------------------- */

static void load_scene(const char *title, const char *path)
{
    say("--- %s ---", title);
    ame_mesh m;
    if (ame_obj_load_file(path, &m) != 0) {
        say("  LOAD FAILED: %s", ame_last_error_detail());
        return;
    }

    /* The marker tier = the POINT groups (one vertex, no faces) - the
     * shape tools/level_to_c.py exports. Geometry groups are collider
     * proxies; they are counted, not spawned. */
    const char *names[16];
    int n = 0, colliders = 0;
    for (int i = 0; i < m.group_count; i++) {
        const ame_mesh_group *g = &m.groups[i];
        if (g->idx_count == 0 && g->vert_count >= 1 && n < 16)
            names[n++] = g->name;
        else if (g->idx_count > 0)
            colliders++;
    }
    say("  %d collider proxy group(s), %d marker(s)", colliders, n);

    /* THE VERDICT PASS - one line per marker, every gate asked (the
     * report is the point of this example; a real loader does the
     * STRICT pass below instead). A marker that fails the #221 grammar
     * never reaches the later gates. */
    g_reserve_players = 0;
    for (int i = 0; i < n; i++) {
        if (ame_prefab_validate_name(names[i]) != 0) {
            say("  %-14s FAIL  %s", names[i], ame_last_error_detail());
            continue;
        }
        if (ame_prefab_preflight(names[i], names[i], NULL, 0.0f) != 0) {
            say("  %-14s FAIL  %s", names[i], ame_last_error_detail());
            continue;
        }
        say("  %-14s ok", names[i]);
    }

    /* THE BATCH GATE (#221): duplicated stable ids only show ACROSS
     * names, and the API reports the FIRST failure (one diagnostic per
     * call). The verdict pass above cannot see this class. */
    if (ame_prefab_validate_names(names, n) != 0) {
        say("  tier batch   FAIL  %s", ame_last_error_detail());
    }

    /* THE STRICT PASS - what the loader actually DOES. Gates in order
     * (batch grammar -> per-marker preflight -> spawn), ALL-OR-NOTHING:
     * the first refusal stops the tier and nothing is spawned, so a
     * 40-marker level never leaves 36 half-built. */
    g_reserve_players = 0;
    if (ame_prefab_validate_names(names, n) != 0) {
        say("  => tier REFUSED at GATE 1 (names): all-or-nothing, 0 spawned");
        ame_mesh_free(&m);
        return;
    }
    for (int i = 0; i < n; i++) {
        if (ame_prefab_preflight(names[i], names[i], NULL, 0.0f) != 0) {
            say("  => tier REFUSED at GATE 2 '%s': all-or-nothing, 0 spawned",
                names[i]);
            ame_mesh_free(&m);
            return;
        }
    }

    /* GATE 3 - spawn. The tier is clean; every spawn carries the #218
     * diagnostic contract for whatever the builders still refuse. The
     * validator's reservation state is PER-PASS (both the preflight and
     * the spawn pass ask it), so it resets here. */
    g_reserve_players = 0;
    g_spawned = 0;
    g_players = 0;
    g_tun_seen = 0.0f;
    for (int i = 0; i < n; i++)
        (void)ame_prefab_spawn(names[i], names[i], NULL, 0.0f);
    say("  => spawned %d/%d (player %d, sidecar tunables %.1f)",
        g_spawned, n, g_players, (double)g_tun_seen);
    ame_mesh_free(&m);
}

/* --- app hooks ---------------------------------------------------------- */

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static int HUD;

ame_loop_desc app_loop(void)
{
    return ame_loop_defaults();
}

int app_init(void)
{
    /* The registry (levels.txt MARKERS): kind prefix -> builder, with the
     * validator on P_. Resolution happens ONCE, here at load. */
    ame_prefab_reset();
    ame_prefab_register_prefix("P_", mk_player, v_one_player,
                               &g_reserve_players);
    ame_prefab_register_prefix("S_", mk_spawn, NULL, NULL);
    ame_prefab_register_prefix("C_", mk_cookie, NULL, NULL);
    ame_prefab_register_prefix("E_", mk_enemy, NULL, NULL);

    say("authoring_pipeline - the marker chain, in order");
    say("");
    load_scene("pipeline_ok.obj (the happy export)",
               OBJ("pipeline_ok.obj"));
    say("");
    load_scene("pipeline_broken.obj (the jam's failure shapes)",
               OBJ("pipeline_broken.obj"));

    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = 800, .vh = 600,
        .pos = { 400.0f, 300.0f, 0.0f },
        .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
    };
    CAM = camera_make(&CAM_desc);
    ame_rp_desc d = {
        .width = 800, .height = 600, .max_quads = 4096,
        .clear = { 0.09f, 0.10f, 0.13f, 1.0f },
        .cam = CAM, .depth_test = true, .blend = true,
    };
    if (rp_init(&d)) {
        fprintf(stderr, "authoring_pipeline: rp_init failed: %s\n",
                ame_last_error());
        return 1;
    }
    HUD = rp_pass_create(&(ame_rp_pass_desc){
        .kind = AME_RP_PASS_TEXTURED, .order = AME_RP_ORDER_DEFAULT + 100 });
    return 0;
}

void app_resize(int w, int h)
{
    CAM_desc.vw = (float)w;
    CAM_desc.vh = (float)h;
    CAM_desc.pos = ame_v3_(w * 0.5f, h * 0.5f, 0);
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
    ame_m4 o = ame_m4_ortho_px_y_up((float)w, (float)h, -1, 1);
    rp_pass_view(HUD, o.m);
}

int app_fixed(float dt)
{
    (void)dt;
    return 0; /* the report is built once in app_init */
}

int app_render(void)
{
    rp_begin_frame();
    rp_pass_begin(&(ame_rp_pass_frame){ .pass = HUD });
    for (int i = 0; i < g_nrep; i++) {
        ame_text_layout lay;
        text_layout_plain(g_rep[i], 0.0f, AME_TEXT_ALIGN_L, 1.0f,
                          AME_FONT_PIXEL, &lay);
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &lay, .x = 16, .y = 16 + 18 * i, .angle = 0.0f,
            .tint = { 0.92f, 0.93f, 0.95f, 1.0f },
            .layer = 1, .face = AME_FONT_PIXEL });
    }
    rp_end_frame();
    return 0;
}
