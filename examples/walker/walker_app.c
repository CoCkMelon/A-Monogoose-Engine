/* walker — the S18 vertical slice (WP5 + WP6 + WP7 in one app).
 *
 * ONE greybox OBJ is the level's single source (level.txt): its
 * K_col_* groups bake SOLID colliders (primitives + mesh proxies), its
 * T_pad group bakes the trigger volume, its S_spawn_p1 point marker
 * spawns through the prefab registry. The same mesh draws the level.
 *
 * A kinematic actor (kinematic.txt) walks it on a fixed step; the
 * third-person follow camera (follow.txt) tracks it - spring arm,
 * SOLID-only occlusion pull-in with smooth return, and the camera.h
 * guards on the projection (s3a/s7: zn/zf re-validated inside
 * camera_make; this app keeps its OWN zn/zf guard visible in desc()).
 *
 * Input: WASD/arrows move (camera-relative), mouse looks (gamepad/touch
 * look map through input.h's action table - sensitivity and deadzone
 * stay input.txt's business), Space/AME_ACT_JUMP jumps. Standing on
 * T_pad raises the trigger "event" the app reports in its HUD string.
 *
 * A real project loads the same OBJ from disk (ame_obj_load_file); the
 * level is embedded here so the demo runs from any cwd and on the web. */
#include <ame/ame.h>
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/follow.h>
#include <ame/geometry.h>
#include <ame/input.h>
#include <ame/kinematic.h>
#include <ame/level.h>
#include <ame/mesh.h>
#include <ame/obj.h>
#include <ame/prefab.h>
#include <ame/render.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---- the greybox level: tiers in one file ------------------------------- */
static const char GREYBOX_OBJ[] =
    "o K_col_box_floor\n"
    "v -15 -0.5 -15\nv 15 -0.5 -15\nv 15 -0.5 15\nv -15 -0.5 15\n"
    "f 1 2 3\nf 1 3 4\n"
    "o K_col_box_wall_a\n"                       /* the camera-occluder wall */
    "v -4 0 -8\nv 4 0 -8\nv 4 3 -8\nv -4 3 -8\n"
    "f 5 6 7\nf 5 7 8\n"
    "o K_col_box_wall_b\n"
    "v 6 0 -8\nv 14 0 -8\nv 14 3 -8\nv 6 3 -8\n"
    "f 9 10 11\nf 9 11 12\n"
    "o K_col_box_step1\n"
    "v 8 0 2\nv 11 0 2\nv 11 0.5 2\nv 8 0.5 2\n"
    "f 13 14 15\nf 13 15 16\n"
    "o K_col_box_step2\n"
    "v 11 0 2\nv 14 0 2\nv 14 1.0 2\nv 11 1.0 2\n"
    "f 17 18 19\nf 17 19 20\n"
    "o K_col_pillar\n"                        /* mesh-proxy route (no suffix) */
    "v -9 0 4\nv -7 0 4\nv -7 0 6\nv -9 0 6\n"
    "f 21 22 23\nf 21 23 24\n"
    "o T_pad\n"
    "v -2 0.01 4\nv 2 0.01 4\nv 2 0.01 8\nv -2 0.01 8\n"
    "f 25 26 27\nf 25 27 28\n"
    "o Vis_only\n"                            /* drawn, never colliding */
    "v -1 0 -4\nv 1 0 -4\nv 1 3 -4\nv -1 3 -4\n"
    "f 29 30 31\nf 29 31 32\n"
    "o S_spawn_p1\n"
    "v 0 0 2\n";

/* ---- state ---------------------------------------------------------------*/
static ame_kin_desc KIN = {
    .radius = 0.4f, .height = 1.8f, .step_height = 0.55f,
    .slope_deg = 50.0f, .gravity = 22.0f, .max_fall = 30.0f, .skin = 0.02f
};
static ame_follow_desc FOL = {
    .arm_length = 7.0f, .arm_height = 1.4f,
    .pitch_min_deg = -60.0f, .pitch_max_deg = 35.0f,
    .fov_deg = 65.0f, .zn = 0.1f, .zf = 400.0f,
    .return_speed = 9.0f, .skin = 0.05f
};

static ame_kin g_kin;
static ame_follow g_fol;
static ame_mesh g_level;
static float g_spawn[3];
static int g_vw = 960, g_vh = 540;
static int g_pad_events;      /* trigger enter count (the demo's "event") */
static bool g_on_pad;
static int g_white;

/* spawn capture: the S_ tier lands the actor where the level says */
static ame_handle spawn_at(void *user, const char *instance_name,
                           const float pos[3], float angle) {
    (void)user; (void)instance_name; (void)angle;
    if (pos) {
        g_spawn[0] = pos[0]; g_spawn[1] = pos[1]; g_spawn[2] = pos[2];
    }
    ame_handle h; memset(&h, 0, sizeof h);
    h.idx = 1; h.gen = 1;
    return h;
}

ame_loop_desc app_loop(void) { return ame_loop_defaults(); }

int app_init(void) {
    if (ame_obj_parse(GREYBOX_OBJ, &g_level) != 0) {
        ame_log(AME_LOG_ERROR, "walker: level parse failed: %s",
                ame_last_error_detail());
        return 1;
    }
    ame_prefab_reset();
    ame_prefab_register_prefix("S_", spawn_at, NULL, NULL);
    ame_level_stats st;
    if (ame_level_bake(&g_level, 4, &st) != AME_ERR_OK) {
        ame_log(AME_LOG_ERROR, "walker: level bake failed: %s",
                ame_last_error_detail());
        return 1;
    }
    ame_log(AME_LOG_INFO, "walker: baked %d colliders, %d triggers, "
            "%d spawns, %d unclaimed", st.proxies, st.triggers,
            st.spawned, st.unclaimed);

    if (ame_kin_make(&g_kin, &KIN, g_spawn) != AME_ERR_OK) {
        ame_log(AME_LOG_ERROR, "walker: actor refused: %s",
                ame_last_error_detail());
        return 1;
    }
    /* the s3a/s7 call-out, kept visible at the app layer too: the
     * descriptor is refused before camera_make ever sees a bad pair */
    if (FOL.zf <= FOL.zn) {
        ame_log(AME_LOG_ERROR, "walker: camera zf must exceed zn");
        return 1;
    }
    if (ame_follow_make(&g_fol, &FOL, g_kin.pos, 3.1415926f, -0.35f)
        != AME_ERR_OK) {
        ame_log(AME_LOG_ERROR, "walker: camera refused: %s",
                ame_last_error_detail());
        return 1;
    }

    g_white = rp_white_texture();
    rp_lighting(&(ame_rp_light){
        .dir = { 0.4f, -0.8f, -0.45f },
        .col = { 1.0f, 0.97f, 0.92f },
        .amb = { 0.30f, 0.33f, 0.40f } });
    rp_frame_clear_mode(4); /* ALL (the enum pin: INHERIT is not a mode) */
    return 0;
}

void app_resize(int w, int h) {
    g_vw = w; g_vh = h;
    rp_viewport(w, h);
    rp_set_camera(&g_fol.cam);
}

/* camera-relative wish from the movement actions */
static void wish_from_input(float wish[3]) {
    float fwd[2] = { sinf(g_fol.yaw), cosf(g_fol.yaw) };
    float rgt[2] = { fwd[1], -fwd[0] };
    float mx = 0.0f, mz = 0.0f;
    if (in_held(AME_ACT_UP))    mz += 1.0f;
    if (in_held(AME_ACT_DOWN))  mz -= 1.0f;
    if (in_held(AME_ACT_RIGHT)) mx += 1.0f;
    if (in_held(AME_ACT_LEFT))  mx -= 1.0f;
    float len = sqrtf(mx * mx + mz * mz);
    float speed = 5.5f;
    if (len > 1.0f) {
        mx /= len; mz /= len;
    }
    wish[0] = (fwd[0] * mz + rgt[0] * mx) * speed;
    wish[1] = 0.0f;
    wish[2] = (fwd[1] * mz + rgt[1] * mx) * speed;
}

int app_fixed(float dt) {
    /* look: mouse deltas this step. Deadzone/sensitivity are input.txt's. */
    float look_x = in_axis(AME_AXIS_MOUSE_X) * 0.0032f;
    float look_y = in_axis(AME_AXIS_MOUSE_Y) * 0.0032f;
    ame_follow_look(&g_fol, &FOL, look_x, look_y);

    float wish[3];
    wish_from_input(wish);
    float jump_y = (in_pressed(AME_ACT_JUMP) && g_kin.grounded) ? 7.5f : 0.0f;
    (void)ame_kin_step(&g_kin, &KIN, wish, jump_y, dt);

    /* trigger volumes -> events: poll the actor's box against T_ shapes */
    ame_aabb at;
    for (int i = 0; i < 3; i++) {
        at.c[i] = g_kin.pos[i];
        at.h[i] = 0.45f;
    }
    at.c[1] = g_kin.pos[1] + 0.9f;
    int hits[32];
    int n = ame_geo_overlap_world(at, hits, 32);
    bool on = false;
    for (int i = 0; i < n && i < 32; i++) {
        uint32_t fl = ame_geo_shape_flags(hits[i]);
        if ((fl & AME_GEO_FLAG_TRIGGER) && !(fl & AME_GEO_FLAG_SOLID))
            on = true;
    }
    if (on && !g_on_pad)
        g_pad_events++;
    g_on_pad = on;

    (void)ame_follow_update(&g_fol, &FOL, g_kin.pos, g_vw, g_vh, dt);
    return 0;
}

int app_render(void) {
    rp_begin_frame();
    rp_set_camera(&g_fol.cam);

    /* the level: the SAME groups that baked the world draw it. Visual-only
     * groups draw in a lighter tint; the trigger pad draws hot when armed. */
    static const float GREY[4]  = { 0.62f, 0.63f, 0.66f, 1.0f };
    static const float LIGHT[4] = { 0.80f, 0.82f, 0.90f, 1.0f };
    static const float PAD[4]   = { 0.25f, 0.65f, 0.35f, 1.0f };
    static const float PADHOT[4]= { 0.95f, 0.55f, 0.20f, 1.0f };
    for (int gi = 0; gi < g_level.group_count; gi++) {
        const ame_mesh_group *g = &g_level.groups[gi];
        if (g->idx_count <= 0)
            continue;
        const float *tint = GREY;
        if (strncmp(g->name, "T_", 2) == 0)
            tint = g_on_pad ? PADHOT : PAD;
        else if (strncmp(g->name, "K_col_", 6) != 0)
            tint = LIGHT;
        rp_set_lit(1);
        rp_push_mesh(&(ame_rp_mesh){
            .tex = g_white,
            .verts = g_level.verts,
            .vert_count = g_level.vert_count,
            .idx = &g_level.idx[g->first_idx],
            .idx_count = g->idx_count,
            .xform = NULL,
            .tint = { tint[0], tint[1], tint[2], tint[3] },
            .layer = 0.5f });
    }

    /* the actor: a greybox box at the kinematic feet (unit cube, flat
     * normals per face, scaled through the xform) */
    static const ame_mesh_vert BOX[] = {
        {{-1,-1,-1},{0,0,-1},{0,0}}, {{1,-1,-1},{0,0,-1},{1,0}},
        {{1, 1,-1},{0,0,-1},{1,1}}, {{-1,1,-1},{0,0,-1},{0,1}},
        {{-1,-1, 1},{0,0, 1},{0,0}}, {{1,-1, 1},{0,0, 1},{1,0}},
        {{1, 1, 1},{0,0, 1},{1,1}}, {{-1,1, 1},{0,0, 1},{0,1}},
        {{-1,-1,-1},{0,-1,0},{0,0}}, {{1,-1,-1},{0,-1,0},{1,0}},
        {{1,-1, 1},{0,-1,0},{1,1}}, {{-1,-1,1},{0,-1,0},{0,1}},
        {{-1, 1,-1},{0, 1,0},{0,0}}, {{1, 1,-1},{0, 1,0},{1,0}},
        {{1, 1, 1},{0, 1,0},{1,1}}, {{-1, 1,1},{0, 1,0},{0,1}},
        {{-1,-1,-1},{-1,0,0},{0,0}}, {{-1,-1,1},{-1,0,0},{1,0}},
        {{-1, 1,1},{-1,0,0},{1,1}}, {{-1, 1,-1},{-1,0,0},{0,1}},
        {{1,-1,-1},{1,0,0},{0,0}}, {{1,-1, 1},{1,0,0},{1,0}},
        {{1, 1, 1},{1,0,0},{1,1}}, {{1, 1,-1},{1,0,0},{0,1}}
    };
    static const unsigned int BOXI[] = {
        0,1,2, 0,2,3,    4,6,5, 4,7,6,
        8,10,9, 8,11,10, 12,13,14, 12,14,15,
        16,17,18, 16,18,19, 20,22,21, 20,23,22
    };
    /* half-extents (0.45 x 0.9 x 0.45) + feet-centred lift */
    float m[16] = {
        0.45f, 0, 0, 0,
        0, 0.9f, 0, 0,
        0, 0, 0.45f, 0,
        g_kin.pos[0], g_kin.pos[1] + 0.9f, g_kin.pos[2], 1
    };
    rp_set_lit(1);
    rp_push_mesh(&(ame_rp_mesh){
        .tex = g_white,
        .verts = BOX, .vert_count = 24,
        .idx = BOXI, .idx_count = 36,
        .xform = m,
        .tint = { 0.85f, 0.45f, 0.30f, 1.0f },
        .layer = 0.25f });
    rp_set_lit(0);
    rp_end_frame();
    return 0;
}

void app_quit(void) {
    ame_mesh_free(&g_level);
}
