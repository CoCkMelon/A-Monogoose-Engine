/* memory_game — app wiring + presentation (hot path, AME_3D build).
 *
 * Split-thread pattern (principles THREADING):
 *   logic thread: mem_step at 1000 Hz; consumes pick intents; computes
 *                 HOVER (raycast from latest mouse atomics) and eases a
 *                 per-card lift; publishes a const render snapshot
 *   main thread  : reads the latest snapshot, draws cards + table + label
 *                 text + billboard scoreboard + SOFTWARE CURSOR in ONE pass
 *
 * The system cursor is hidden through the platform-neutral app service —
 * some GL/Wayland setups
 * lose it — and the game draws its own in-scene cursor quad instead.
 */
#include <ame/app.h>
#include <ame/audio.h>
#include <ame/camera.h>
#include <ame/geometry.h>
#include <ame/input.h>
#include <ame/math.h>
#include <ame/particles.h>
#include <ame/render.h>
#include <ame/text.h>
#include <ame/vshadow.h>

#include <stdio.h>
#include <inttypes.h>
#include <string.h>

#include "mem_sim.h"
#include "mem_net.h"
#include "mem_config.h"

#define GRID_COLS 4
#define GRID_ROWS 4
#define CARD_W 1.0f
#define CARD_H 1.0f
#define GAP 0.25f
#define HOVER_LIFT 0.22f   /* world units a hovered card raises */
#define HOVER_EASE  0.02f  /* per 1 ms step (~50 ms time constant) */

/* --- render snapshot (logic publishes, main reads) ------------------------ */
typedef struct {
    float x[MEM_MAX_CARDS], y[MEM_MAX_CARDS], z[MEM_MAX_CARDS];
    float angle[MEM_MAX_CARDS];
    float lift[MEM_MAX_CARDS];   /* hover raise (presentation only) */
    uint8_t matched[MEM_MAX_CARDS];
    uint8_t pair[MEM_MAX_CARDS];
    int count;
    int score[2];
    int turn;
    int phase;      /* mem_phase */
    int hover;      /* hovered card idx or -1 (pickable) */
    float sim_t;    /* deterministic sim seconds (effect clock) */
    float matched_at[MEM_MAX_CARDS]; /* sim t each card matched (fx) */
    float over_t;                    /* sim t the game ended (fx) */
    int winner;     /* -2 while playing, -1 tie, 0/1 winner */
    uint8_t online; /* Stage 1: thin client of an authoritative server */
    uint8_t you;    /* our player slot when online */
    uint8_t opp_left;
    uint8_t srv_gone;
} mem_snap;
AME_SNAP_DEFINE(mem_snap)

static mem_game G;
static mem_snap_snap SNAP;
static ame_camera CAM;
static ame_cam_desc CAM_desc;   /* setup state: the ONE source of truth */
static void mem_fit_camera(void); /* defined with the resize hook */

/* Stage 1: online mode (AME_SERVER=host:port). The local hot-seat sim
 * stays the default; online, the app is a THIN VIEW: the authoritative
 * server owns the game, the local mem_game is a render-only mirror
 * driven by server messages, and clicks become open-card intents. */
static mem_game *SIM = &G;
static mem_client CLI;
static int CLI_FD = -1;
static mem_net_rx CLI_RX;
static int g_online;
static int g_srv_gone;
static mem_config CFG; /* launch config, read once at boot (no getenv later) */
static int g_autoplay;

/* click intents are owned by the input module; the logic thread consumes
 * them through in_click_consumed(). */

/* audio voice ids */
static int au_flip = -1, au_match = -1, au_miss = -1, au_win = -1;

/* hover lift easing (logic thread, presentation-only) */
static float g_lift[MEM_MAX_CARDS];

/* screenshot mode (Stage 0 exit: render verifiable headless) */
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
static int g_shot_frames_left = -1;
static char g_shot_path[256];

/* per-pair cached text layouts (face labels) */
static ame_text_layout pair_layout[32];
static int pair_layout_count;

/* app-created render passes: the lit scene pass (the vertex shadow is
 * vshadow's coverage quad in this pass; post is uniform) */
static int g_lit_pass;

/* Card shadows: the VERTEX-PROJECTED system (vshadow, docs/vshadow.txt)
 * - the cards' quads project onto the table along the key light every
 * frame and the soft field is one small coverage upload. This replaces
 * the 2048^2 shadow-map pre-pass: same look class, no second pass over
 * the batch and no depth buffer churn. */
static ame_vshadow *g_vsh;
static int g_vsh_tex = -1;
#define VSH_FIELD 256
static uint8_t g_vsh_cov[VSH_FIELD * VSH_FIELD];

/* the cursor cone casts its own field (g_vsh_cur): one blended quad
 * ABOVE the card faces, so the shadow reads on the table AND across the
 * cards - the card field below is masked by them. Both fields are 256^2,
 * but the cursor's window is the 1m square around the aim spot
 * (VSH_CUR_HALF), not the table: the cone's blob is ~25cm across, and at
 * table scale (2.3cm/texel) it was ~11 texels - every penumbra structure
 * magnified into a uniform smudge on screen. At 3.9mm/texel the contact
 * ramp and the travel gradient actually resolve. */
#define VSH_FIELD_CUR 256
#define VSH_CUR_HALF 0.5f
static ame_vshadow *g_vsh_cur;
static int g_vsh_cur_tex = -1;
static uint8_t g_vsh_cur_cov[VSH_FIELD_CUR * VSH_FIELD_CUR];
/* one field texture per receiving card face (max 3 near the cone) */
#define VSH_FACE_SLOTS 3
static int g_vsh_face_tex[VSH_FACE_SLOTS];
static uint8_t g_vsh_face_cov[VSH_FACE_SLOTS][VSH_FIELD_CUR * VSH_FIELD_CUR];

static void board_pos(int i, float out[3]) {
    int cx = i % GRID_COLS, cy = i / GRID_COLS;
    float w = GRID_COLS * (CARD_W + GAP) - GAP;
    float d = GRID_ROWS * (CARD_H + GAP) - GAP;
    out[0] = -w * 0.5f + CARD_W * 0.5f + cx * (CARD_W + GAP);
    out[2] = -d * 0.5f + CARD_H * 0.5f + cy * (CARD_H + GAP);
    out[1] = 0;
}

static void publish_snapshot(int hover) {
    /* ZERO-INITIALISED, and deliberately so. The seqlock copies the WHOLE
     * struct - sizeof(mem_snap), every byte - into the shared buffer, and
     * the render thread copies the whole struct back out of it. Only the
     * first `count` entries of the per-card arrays are filled below, and
     * the default board is 4x4 = 16 cards against MEM_MAX_CARDS = 64, so
     * an uninitialised tail published INDETERMINATE stack bytes on every
     * frame: undefined behaviour (C11 6.2.6.1p5 - reading an indeterminate
     * float may read a trap representation), and the logic thread's stack
     * residue handed to the render thread. Nothing reads past `count`
     * today, so no wrong pixel reaches the screen - which is exactly why
     * it went unnoticed; the day a reader iterates the arrays to
     * MEM_MAX_CARDS, the garbage becomes visible. */
    mem_snap s = { 0 };
    s.count = SIM->count;
    s.score[0] = SIM->score[0];
    s.score[1] = SIM->score[1];
    s.turn = SIM->turn;
    s.phase = (int)SIM->phase;
    s.hover = hover;
    s.sim_t = SIM->t;
    s.over_t = SIM->over_t;
    for (int i = 0; i < SIM->count; i++)
        s.matched_at[i] = SIM->card[i].matched_at;
    s.winner = mem_over(SIM) ? mem_winner(SIM) : -2;
    s.online = (uint8_t)g_online;
    s.you = CLI.you < 0 ? 0 : (uint8_t)CLI.you;
    s.opp_left = CLI.opp_left < 0 ? 0 : (uint8_t)CLI.opp_left;
    s.srv_gone = (uint8_t)g_srv_gone;
    for (int i = 0; i < SIM->count; i++) {
        float p[3];
        board_pos(i, p);
        s.x[i] = p[0];
        s.y[i] = p[1];
        s.z[i] = p[2];
        s.angle[i] = SIM->card[i].angle;
        s.lift[i] = SIM->card[i].matched ? 0.0f : g_lift[i];
        s.matched[i] = SIM->card[i].matched;
        s.pair[i] = SIM->card[i].pair;
    }
    mem_snap_publish(&SNAP, &s);
}

/* drain pending server messages into the mirror (logic-thread tick) */
static void online_pump(void) {
    if (!g_online || CLI_FD < 0)
        return;
    mem_msgv m;
    int r;
    while ((r = mem_net_rx_step(&CLI_RX, CLI_FD, &m)) == 1)
        mem_client_on(&CLI, &m);
    if (r < 0) {
        g_srv_gone = 1;
        printf("ame: server connection lost\n");
    }
}

/* --- app hooks (engine calls these; loop.txt) ------------------------------ */

/* loop declaration (app.h, loop.txt): this app is stepped at a fixed rate,
 * so dt is exactly 1/hz every call and replays stay frame-rate independent.
 * ame_loop_defaults() = FIXED 1000 Hz, 4-step gate: copy and change hz. */
ame_loop_desc app_loop(void) {
    return ame_loop_defaults();
}

int app_init(void) {
    if (!in_bind_button(AME_ACT_CONFIRM, AME_BTN_LEFT))
        return 1;
    /* device abstraction: the same action answers to gamepad A on any
     * pad the backend registers in slot 0 (input.txt) */
    (void)in_bind_gamepad(AME_ACT_CONFIRM, 0, AME_GP_A);
    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_PERSP3D,
        .pos = { 0.0f, 3.2f, 3.4f },
        .look = { 0.0f, 0.0f, 0.0f },
        .up = { 0.0f, 1.0f, 0.0f },   /* REQUIRED for PERSP3D */
        .fov_deg = 50.0f,            /* DEGREES - camera_make converts once */
        .zn = 0.1f, .zf = 100.0f,
        .zoom = 1,
        .snap = 0,                   /* 3D: never snap the eye to pixels */
        .vw = 1280, .vh = 720,
    };
    mem_fit_camera();                /* frames the board, then makes the camera */

ame_rp_desc d = {
        .width = 1280, .height = 720,
        .max_quads = 16384,
        .cam = CAM,
        .clear = { 0.07f, 0.08f, 0.12f, 1.0f },
        .depth_test = true,
        .blend = true,
    };
    /* rp_init returns the code now; this app used to discard it, so a
     * malformed descriptor fell through to the first frame and the failure
     * surfaced as a blank screen with no message. */
    if (rp_init(&d) != AME_ERR_OK) {
        ame_log_last_error();
        return 1;
    }

    /* Passes the app needs: LIT for the table/cards, POST for the subtle
     * Stage 2 vignette. No SHADOW pass: the cards' shadows are the
     * vertex-projected vshadow field (see below), not a depth pre-pass. */
    ame_rp_pass_desc litd = { .kind = AME_RP_PASS_LIT };
    g_lit_pass = rp_pass_create(&litd);
    ame_rp_pass_desc postd = { .kind = AME_RP_PASS_POST };
    rp_pass_create(&postd);
    rp_post(&(ame_rp_post){ .tint = { 1, 1, 1 }, .vignette = 0.28f });

    /* Stage 2 forward lighting: warm key light from the player's upper
     * left, cool ambient fill, a soft point light over the table. The
     * label text/billboards stay UNLIT (pass 0) for clarity. */
    rp_lighting(&(ame_rp_light){ .dir = { -0.35f, -0.9f, -0.25f },
        .col = { 1.00f, 0.95f, 0.85f }, .amb = { 0.42f, 0.44f, 0.52f } });
    rp_point_light(&(ame_rp_point_light){ .pos = { 0.0f, 2.6f, 0.0f },
        .col = { 0.22f, 0.20f, 0.16f }, .range = 6.5f });

    /* Card shadows: the key light casts the cards onto the table - as
     * VERTEX-PROJECTED geometry (vshadow), not the 2048^2 shadow map.
     * Direction matches the key light; the soft halfwidth is in world
     * units at the table. The field texture is COVERAGE (comps 1) and is
     * rewritten in place every frame. */
    g_vsh = ame_vshadow_create();
    if (g_vsh) {
        static const float table_pt[3] = { 0, 0, 0 };
        static const float up_n[3] = { 0, 1, 0 };
        static const float key_dir[3] = { -0.35f, -0.9f, -0.25f };
        ame_vshadow_receiver(g_vsh, table_pt, up_n);
        ame_vshadow_light_dir(g_vsh, key_dir, 0.13f);
        ame_vshadow_set_cull(g_vsh, false); /* card faces are single quads */
        memset(g_vsh_cov, 0, sizeof g_vsh_cov);
        g_vsh_tex = rp_load_texture(g_vsh_cov, VSH_FIELD, VSH_FIELD, 1,
                                    false);
    }

    /* The cursor cone's own caster set: same receiver and key light, a
     * separate field so the card shadows stay below the cards and the
     * cursor's shadow rides above them. The texture is loaded AFTER
     * g_vsh_tex on purpose - the batch sorts pass->tex->layer, so this
     * quad draws last and neither shadow layer can mask the other. */
    g_vsh_cur = ame_vshadow_create();
    if (g_vsh_cur) {
        static const float table_pt[3] = { 0, 0, 0 };
        static const float up_n[3] = { 0, 1, 0 };
        static const float key_dir[3] = { -0.35f, -0.9f, -0.25f };
        ame_vshadow_receiver(g_vsh_cur, table_pt, up_n);
        /* one shared key light for both fields: penumbra is the light's
         * angular slope now (docs/vshadow.txt), and the edge width
         * scales with caster travel, so the 5mm-elevated cards get
         * crisp contact edges while the 0.3m-high cone stays soft -
         * no per-scale tuning. */
        ame_vshadow_light_dir(g_vsh_cur, key_dir, 0.13f);
        ame_vshadow_set_cull(g_vsh_cur, false); /* open cone shell */
        memset(g_vsh_cur_cov, 0, sizeof g_vsh_cur_cov);
        g_vsh_cur_tex = rp_load_texture(g_vsh_cur_cov, VSH_FIELD_CUR,
                                        VSH_FIELD_CUR, 1, false);
        for (int i = 0; i < VSH_FACE_SLOTS; i++) {
            memset(g_vsh_face_cov[i], 0, sizeof g_vsh_face_cov[i]);
            g_vsh_face_tex[i] = rp_load_texture(g_vsh_face_cov[i],
                                                VSH_FIELD_CUR, VSH_FIELD_CUR,
                                                1, false);
        }
    }

    if (text_init(true) >= 0) {
        /* face symbols are PIXEL-face ink printed on the card plane:
         * crisp under the oblique camera (the SMOOTH hires face blurred
         * into soup on the tilted quads). Laid out once, sized to the
         * card at draw time from the layout's own pixel height. */
        char buf[16];
        pair_layout_count = (GRID_COLS * GRID_ROWS) / 2;
        if (pair_layout_count > 32)
            pair_layout_count = 32;
        for (int p = 0; p < pair_layout_count; p++) {
            snprintf(buf, sizeof buf, "%d", p + 1);
            text_layout(buf, 0, AME_TEXT_ALIGN_C, 2.0f, AME_FONT_PIXEL , &pair_layout[p]);
        }
    }

    ame_synth_cfg flip = { .wave = AME_WAVE_TRIANGLE, .freq = 660.0f,
        .gain = 0.25f, .pan = 0, .attack = 0.002f, .hold = 0.03f,
        .release = 0.05f, .loop = false };
    au_flip = audio_new_synth(&flip);
    ame_synth_cfg match = { .wave = AME_WAVE_SINE, .freq = 880.0f,
        .gain = 0.3f, .pan = 0, .attack = 0.005f, .hold = 0.08f,
        .release = 0.12f, .loop = false };
    au_match = audio_new_synth(&match);
    ame_synth_cfg miss = { .wave = AME_WAVE_SAW, .freq = 180.0f,
        .gain = 0.18f, .pan = 0, .attack = 0.004f, .hold = 0.05f,
        .release = 0.1f, .loop = false };
    au_miss = audio_new_synth(&miss);
    ame_synth_cfg win = { .wave = AME_WAVE_SQUARE, .freq = 440.0f,
        .gain = 0.2f, .pan = 0, .attack = 0.01f, .hold = 0.2f,
        .release = 0.3f, .loop = false };
    au_win = audio_new_synth(&win);

    /* launch config: the whole AME_* env surface, parsed once (pure
     * libc, no SDL) — app wiring never calls getenv after this. */
    mem_config_from_env(&CFG);
    g_autoplay = CFG.autoplay.enabled ? 1 : 0;

    ame_geo_reset();
    /* Stage 1: online mode. The server owns the game; the local sim
     * becomes a render-only mirror. Any failure falls back to local
     * hot-seat so the app never dead-ends. */
    if (CFG.server.enabled) {
        const char *host = CFG.server.host;
        unsigned port = CFG.server.port;
        mem_client_init(&CLI);
        mem_net_rx_init(&CLI_RX);
        for (int try = 0; try < 3 && CLI_FD < 0; try++) {
            CLI_FD = mem_net_connect(host, (uint16_t)port, 500);
            if (CLI_FD < 0)
                ame_sleep_seconds(0.2);
        }
        if (CLI_FD >= 0
            && mem_net_send(CLI_FD, MEM_MSG_JOIN, 0xff, 0, 0, NULL, 0) == 0) {
            double deadline = ame_time_seconds() + 3.0;
            while (CLI.states == 0 && ame_time_seconds() < deadline) {
                mem_msgv m;
                int r;
                while ((r = mem_net_rx_step(&CLI_RX, CLI_FD, &m)) == 1)
                    mem_client_on(&CLI, &m);
                if (r < 0)
                    break;
                ame_sleep_seconds(0.001);
            }
        }
        if (CLI_FD >= 0 && CLI.states > 0) {
            g_online = 1;
            SIM = &CLI.g;
            printf("ame: online as player %d (%s:%u)\n", CLI.you, host,
                   port);
        } else {
            if (CLI_FD >= 0) {
                mem_net_close(CLI_FD);
                CLI_FD = -1;
            }
            printf("ame: AME_SERVER unreachable, falling back to local\n");
        }
    }
    if (!g_online) {
        /* Stage 0 exit: "replay with a fixed seed is deterministic".
         * Default keeps the classic board (golden tests); AME_SEED
         * replays any specific shuffle. */
        uint32_t seed = CFG.seed.seed;
        printf("ame: memory board seed=0x%08" PRIx32 "\n", seed);
        mem_reset(&G, GRID_COLS, GRID_ROWS, seed);
    }
    for (int i = 0; i < G.count; i++) {
        float p[3];
        board_pos(i, p);
        ame_aabb box;
        box.c[0] = p[0]; box.c[1] = p[1]; box.c[2] = p[2];
        box.h[0] = CARD_W * 0.5f; box.h[1] = 0.02f; box.h[2] = CARD_H * 0.5f;
        ame_geo_add_aabb(box, 0);
    }
    ame_geo_rebuild_broadphase();

    mem_snap_snap_init(&SNAP);
    publish_snapshot(-1);

    /* software cursor: the game draws its own; hide the system one */
    ame_cursor_visible(false);

    if (CFG.fakemouse.present)
        in_on_mouse_move(CFG.fakemouse.x,
                         CFG.fakemouse.y); /* logic thread picks it up next step */

    if (CFG.shot.present) {
        snprintf(g_shot_path, sizeof g_shot_path, "%s", CFG.shot.path);
        g_shot_frames_left = CFG.shot.frames;
    }
    return 0;
}

void app_resize(int w, int h) {
    /* engine already did rp_viewport; rebuild projection so the aspect
     * never stretches the scene */
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    mem_fit_camera();
}

/* Aspect-fit framing: landscape keeps the proven close framing; any
 * narrower aspect (portrait phones) pulls the camera back along the
 * SAME view direction until the whole board + flips fit both axes. */
static void mem_fit_camera(void) {
    const float L0 = sqrtf(3.2f * 3.2f + 3.4f * 3.4f);
    float d = L0;
    if (CAM_desc.vh > 0 && CAM_desc.vw > 0) {
        float aspect = (float)CAM_desc.vw / (float)CAM_desc.vh;
        if (aspect < 1280.0f / 720.0f) {
            float tv = tanf(CAM_desc.fov_deg * (float)AME_PI / 360.0f);
            float th = tv * aspect;
            float dw = 3.0f / (th > 1e-4f ? th : 1e-4f);
            float dv = 3.1f / (tv > 1e-4f ? tv : 1e-4f);
            d = dw > dv ? dw : dv;
            if (d < L0)
                d = L0;
        }
    }
    float k = d / L0;
    CAM_desc.pos = ame_v3_(0.0f, 3.2f * k, 3.4f * k);
    CAM = camera_make(&CAM_desc);
    rp_set_camera(&CAM);
}

/* --- hover + fixed step ----------------------------------------------------- */

static bool card_pickable(int i) {
    return (SIM->phase == MEM_PHASE_PICK1 || SIM->phase == MEM_PHASE_PICK2)
        && i >= 0 && i < SIM->count
        && !SIM->card[i].matched && SIM->card[i].state == MEM_CARD_DOWN;
}

/* online: is it THIS client's move right now? */
static bool my_move(void) {
    return !g_online || (SIM->turn == CLI.you && CLI.opp_left < 0);
}

/* ray from latest mouse atomics; returns hovered static-shape idx or -1 */
static int hover_from_mouse(void) {
    float mx, my;
    in_mouse_pos(&mx, &my);
    float o[3], d[3];
    camera_screen_ray(&CAM, mx, my, o, d);
    ame_ray r;
    r.o[0] = o[0]; r.o[1] = o[1]; r.o[2] = o[2];
    r.d[0] = d[0]; r.d[1] = d[1]; r.d[2] = d[2];
    r.tmax = 100.0f;
    ame_hit h;
    if (ame_geo_raycast(r, &h) && h.shape >= 0)
        return h.shape;
    return -1;
}

static void try_pick(void) {
    float mx = 0, my = 0;
    bool have = in_click_consumed(&mx, &my);
    /* touch taps arrive NORMALIZED and, on SDL, alongside a synthesized
     * mouse click: drain the tap queue every step so gestures never
     * pile up, and use its point when no click came (tap-only stacks) */
    float tx, ty;
    if (in_tap_consumed(&tx, &ty) && !have) {
        mx = tx * (float)CAM.vw;
        my = ty * (float)CAM.vh;
        have = true;
    }
    if (!have)
        return;

    if (mem_over(SIM)) {
        if (g_online) {
            /* rematch vote: the server restarts when everyone asked */
            mem_net_send(CLI_FD, MEM_MSG_JOIN, 0, 0, 0, NULL, 0);
            return;
        }
        mem_reset(&G, GRID_COLS, GRID_ROWS, (uint32_t)G.picks + 1);
        memset(g_lift, 0, sizeof g_lift);
        publish_snapshot(-1);
        return;
    }

    float o[3], d[3];
    camera_screen_ray(&CAM, mx, my, o, d);
    ame_ray r;
    r.o[0] = o[0]; r.o[1] = o[1]; r.o[2] = o[2];
    r.d[0] = d[0]; r.d[1] = d[1]; r.d[2] = d[2];
    r.tmax = 100.0f;
    ame_hit h;
    if (ame_geo_raycast(r, &h) && h.shape >= 0) {
        if (g_online) {
            /* thin view: send the intent; the server's OPENED echo
             * flips the mirror (and the exact same animation) */
            if (card_pickable(h.shape) && my_move())
                mem_net_send(CLI_FD, MEM_MSG_OPEN, (uint8_t)h.shape, 0, 0,
                             NULL, 0);
        } else if (mem_pick(&G, h.shape)) {
            audio_play(au_flip);
        }
    }
}

int app_fixed(float dt) {
    int prev_phase = (int)SIM->phase;
    online_pump();
    try_pick();

    /* AME_AUTOPLAY=1 (local mode only): deterministic honest-memory
     * bot drives the game so headless captures (with
     * AME_FIXED_FRAME_DT) can prove effects/animation byte-exactly.
     * Read once at boot (g_autoplay): no getenv on the 1000 Hz path. */
    if (!g_online && g_autoplay) {
        static double acc = 0;
        acc += dt;
        if (acc > 0.35) {
            acc = 0;
            if (!mem_over(SIM)
                && (SIM->phase == MEM_PHASE_PICK1
                    || SIM->phase == MEM_PHASE_PICK2)) {
                int slot = SIM->phase == MEM_PHASE_PICK1 ? 0 : 1;
                int choice = -1;
                int n = SIM->count;
                if (slot == 0) {
                    for (int p = 0; p < 256 && choice < 0; p++) {
                        int a2 = -1, b2 = -1;
                        for (int i = 0; i < n; i++) {
                            if (SIM->card[i].matched) continue;
                            if (SIM->card[i].state != MEM_CARD_DOWN) continue;
                            if (SIM->card[i].pair == (uint8_t)p) {
                                if (a2 < 0) a2 = i; else b2 = i;
                            }
                        }
                        if (a2 >= 0 && b2 >= 0) { choice = a2; break; }
                    }
                    if (choice < 0)
                        for (int i = 0; i < n; i++)
                            if (!SIM->card[i].matched
                                && SIM->card[i].state == MEM_CARD_DOWN) {
                                choice = i; break;
                            }
                } else if (SIM->first >= 0) {
                    int fp = SIM->card[SIM->first].pair;
                    for (int i = 0; i < n; i++)
                        if (i != SIM->first && !SIM->card[i].matched
                            && SIM->card[i].state == MEM_CARD_DOWN
                            && SIM->card[i].pair == (uint8_t)fp) {
                            choice = i; break;
                        }
                    if (choice < 0)
                        for (int i = 0; i < n; i++)
                            if (i != SIM->first && !SIM->card[i].matched
                                && SIM->card[i].state == MEM_CARD_DOWN) {
                                choice = i; break;
                            }
                }
                if (choice >= 0 && mem_pick(&G, choice))
                    audio_play(au_flip);
            }
        }
    }

    int hover = hover_from_mouse();
    int hover_pickable = card_pickable(hover) && my_move() ? hover : -1;

    /* ease each card's lift toward its target (presentation only) */
    for (int i = 0; i < SIM->count; i++) {
        float target = (i == hover_pickable) ? HOVER_LIFT : 0.0f;
        g_lift[i] += (target - g_lift[i]) * HOVER_EASE;
        if (target == 0.0f && g_lift[i] < 0.001f)
            g_lift[i] = 0.0f;
    }

    mem_step(SIM, dt); /* dt = the caller's fixed step (loop.txt: the
                        * logic thread passes 1 ms; the fixed-frame QA
                        * mode passes one render frame) */
    if (prev_phase != (int)SIM->phase) {
        if (SIM->phase == MEM_PHASE_RESOLVE && SIM->was_match) {
            audio_play(au_match);
            /* device feedback through the abstraction: a no-op when
             * no pad is plugged in (input.txt DEVICES, rumble) */
            (void)in_gamepad_rumble(0, 0.6f, 0.9f, 120);
        }
        else if (SIM->phase == MEM_PHASE_RESOLVE)
            audio_play(au_miss);
        if (SIM->phase == MEM_PHASE_OVER)
            audio_play(au_win);
    }
    publish_snapshot(hover_pickable);
    return 0;
}

/* --- drawing ---------------------------------------------------------------- */

/* vertical travel of a flipping card: pure rotation about the card's X
 * axis at table level drives the lower corner hh*sin(a) THROUGH the
 * table plane. A real hand lifts the card while turning it, so the card
 * rides an arc: rise = (half height + clearance) * sin(a), peaking at
 * 90 deg exactly high enough that the lowest corner stays above the
 * table, and settling back to flat at 0/180. Presentation-only (derived
 * from the snapshot angle; the sim stays pure). */
static float card_flip_lift(float angle_deg)
{
    float sa = sinf(angle_deg * (float)AME_PI / 180.0f);
    if (sa < 0.0f)
        sa = -sa;
    return (CARD_H * 0.5f + 0.06f) * sa;
}

/* world-space corners of card i's face quad (flip rotation + lift) -
 * shared by the draw and the shadow soup so they can never disagree */
static void card_corners(const mem_snap *s, int i, float q[4][3]) {
    float a = s->angle[i] * (float)AME_PI / 180.0f;
    float sa = sinf(a), ca = cosf(a);
    float cx = s->x[i];
    float cy = s->y[i] + s->lift[i] + card_flip_lift(s->angle[i]);
    float cz = s->z[i];
    float hw = CARD_W * 0.5f, hh = CARD_H * 0.5f;
    const float px[4] = { -hw, hw, hw, -hw };
    const float pz[4] = { -hh, -hh, hh, hh };
    for (int k = 0; k < 4; k++) {
        q[k][0] = cx + px[k];
        q[k][1] = cy + pz[k] * sa + 0.005f;
        q[k][2] = cz + pz[k] * ca;
    }
}

static void card_quad(const mem_snap *s, int i, float layer) {
    /* flip = rotation about the card's X axis: local (px,pz) ->
     * y' = pz*sin(a), z' = pz*cos(a). 0 deg = face down, 180 = face up. */
    float a = s->angle[i] * (float)AME_PI / 180.0f;
    float sa = sinf(a), ca = cosf(a);
    float corners[4][3];
    card_corners(s, i, corners);
    float *q0 = corners[0], *q1 = corners[1], *q2 = corners[2],
          *q3 = corners[3];
    bool open_side = s->angle[i] > 90.0f;
    bool hovered = (i == s->hover);
    float tint[4];
    if (s->matched[i]) {
        tint[0] = 0.35f; tint[1] = 0.9f; tint[2] = 0.45f; tint[3] = 1.0f;
    } else if (open_side) {
        tint[0] = 0.92f; tint[1] = 0.89f; tint[2] = 0.78f; tint[3] = 1.0f;
    } else {
        tint[0] = 0.75f; tint[1] = 0.45f; tint[2] = 0.55f; tint[3] = 1.0f;
    }
    if (hovered) { /* hover glow: brighten toward white */
        tint[0] = tint[0] * 0.6f + 0.4f;
        tint[1] = tint[1] * 0.6f + 0.4f;
        tint[2] = tint[2] * 0.6f + 0.4f;
    }
    /* lit by the engine: the visible side's normal turns toward the
     * key light as the card flips, so the face catches light naturally */
    float ny = ca >= 0 ? ca : -ca;
    float nz = ca >= 0 ? sa : -sa;
    ame_rp_pass_frame lit = { g_lit_pass };
    rp_pass_begin(&lit);
    rp_set_lit(1);
    rp_set_normal((float[3]){ 0.0f, ny, nz });
    ame_rp_quad q;
    q.tex = rp_white_texture();
    q.p0[0] = q0[0]; q.p0[1] = q0[1]; q.p0[2] = q0[2];
    q.p1[0] = q1[0]; q.p1[1] = q1[1]; q.p1[2] = q1[2];
    q.p2[0] = q2[0]; q.p2[1] = q2[1]; q.p2[2] = q2[2];
    q.p3[0] = q3[0]; q.p3[1] = q3[1]; q.p3[2] = q3[2];
    q.u0 = 0; q.v0 = 0; q.u1 = 1; q.v1 = 1;
    q.tint[0] = tint[0]; q.tint[1] = tint[1];
    q.tint[2] = tint[2]; q.tint[3] = tint[3];
    q.layer = layer;
    rp_push_quad(&q);
    rp_set_lit(0);
}

/* pose mapping text layout space onto the card's flipping face.
 * The label rotates WITH the flip: recomputed from the live angle every
 * frame. Basis: right=+x (screen-right from this camera), text-down =
 * (0,-sa,-ca) so that at a=180 layout +y maps to +z, i.e. toward the
 * viewer = screen-down, and the digit reads correctly (the panel's own
 * "down" (0,sa,ca) points screen-up here and would flip the text). The
 * basis is left-handed (a reflection, not a rotation): exactly what the
 * face-up side needs, and the engine does no face culling. n=(0,-ca,sa)
 * is the FACE normal (up when open); the label sits on the face: offset
 * along +n. */
static void card_label_pose(const mem_snap *s, int i,
                            const ame_text_layout *l, float pose[16]) {
    float a = s->angle[i] * (float)AME_PI / 180.0f;
    float sa = sinf(a), ca = cosf(a);
    float lift = s->lift[i] + card_flip_lift(s->angle[i]);
    ame_v3 right = ame_v3_(1, 0, 0);
    ame_v3 ydir  = ame_v3_(0, -sa, -ca);   /* DOWN the card face */
    ame_v3 up    = ame_v3_(0,  sa,  ca);   /* UP the card face   */
    ame_v3 nrm   = ame_v3_(0, -ca, sa);
    /* px metrics -> card units: size by INK (cap height), not by the
     * line box - line_h carries leading, so fitting l->h left the print
     * timid and off-centre. The print fills ~62% of the card height and
     * is centred on its ink box (the old fixed 1.15/font_px ignored the
     * layout scale entirely and overflowed the card: cropped symbols). */
    const float ink_w = l->ink_x1 - l->ink_x0;
    const float ink_h = l->ink_y1 - l->ink_y0;
    const float gs = (ink_h > 0.0f) ? (CARD_H * 0.62f) / ink_h : 0.1f;
    ame_v3 t = ame_v3_(s->x[i], lift + 0.004f, s->z[i]);
    t = ame_v3_add(t, ame_v3_scale(nrm, 0.012f));
    /* centre the INK box (tight glyph bounds) on the face, not the line
     * box: leading/side bearings otherwise shift the print off-centre */
    t = ame_v3_sub(t, ame_v3_scale(right, (l->ink_x0 + ink_w * 0.5f) * gs));
    t = ame_v3_sub(t, ame_v3_scale(ydir, (l->ink_y0 + ink_h * 0.5f) * gs));
    /* col1 is the pose's +y. ame_text_draw negates the layout's y-DOWN
     * offsets itself, so +y here is UP the face while the ink hangs below the
     * anchor - the centring above still uses ydir (down) for that reason. */
    pose[0] = right.x * gs; pose[4] = up.x * gs; pose[8] = nrm.x;  pose[12] = t.x;
    pose[1] = right.y * gs; pose[5] = up.y * gs; pose[9] = nrm.y;  pose[13] = t.y;
    pose[2] = right.z * gs; pose[6] = up.z * gs; pose[10] = nrm.z; pose[14] = t.z;
    pose[3] = 0; pose[7] = 0; pose[11] = 0; pose[15] = 1;
}

/* camera-facing pose for a text block whose TOP-LEFT anchor is at (wx,wy,wz).
 * layout +x -> camera right; the pose's +y is CAMERA UP (world_y_up), because
 * ame_text_draw turns the layout's y-down offsets into -y itself. */
static void billboard_pose(float pose[16], float wx, float wy, float wz,
                           float scale) {
    ame_v3 f = ame_v3_norm(ame_v3_sub(CAM.look, CAM.pos));
    ame_v3 r = ame_v3_norm(ame_v3_cross(f, CAM.up));
    ame_v3 u = ame_v3_cross(r, f);
    pose[0] = r.x * scale; pose[4] = u.x * scale; pose[8] = 0;  pose[12] = wx;
    pose[1] = r.y * scale; pose[5] = u.y * scale; pose[9] = 0;  pose[13] = wy;
    pose[2] = r.z * scale; pose[6] = u.z * scale; pose[10] = 0; pose[14] = wz;
    pose[3] = 0; pose[7] = 0; pose[11] = 0; pose[15] = 1;
}

/* where the cursor cone points: the live card surface under the mouse -
 * the hovered card's face height (lift + flip included) when there is
 * one, else the resting card-face plane. The old aim was a constant
 * "table plane" 0.02; the cursor points at the CARDS' height now.
 * Returns false when the ray misses the board. Render thread reads the
 * latest input atomics (read-only) - sub-tick smooth, no sim mutation. */
/* the card's live receiving plane: the face centre and its up-facing
 * normal (the side the key light is on) from the flip transform */
static void card_face_plane(const mem_snap *s, int i, float pt[3], float n[3])
{
    float a = s->angle[i] * (float)AME_PI / 180.0f;
    float sa = sinf(a), ca = cosf(a);
    float lift = s->lift[i] + card_flip_lift(s->angle[i]);
    pt[0] = s->x[i];
    pt[1] = s->y[i] + lift + 0.005f;
    pt[2] = s->z[i];
    n[0] = 0;
    n[1] = -ca;
    n[2] = sa;
    /* the RECEIVING side is the one the camera sees (the shadow must
     * land on the printed face the player is looking at): +z for this
     * fixed camera, +y when the card is flat */
    if (n[2] < 0.0f || (n[2] == 0.0f && n[1] < 0.0f)) {
        n[1] = -n[1];
        n[2] = -n[2];
    }
}

static bool cursor_spot(const mem_snap *s, ame_v3 *out) {
    float mx, my;
    in_mouse_pos(&mx, &my);
    float o[3], d[3];
    camera_screen_ray(&CAM, mx, my, o, d);
    if (d[1] > -1e-4f)
        return false; /* ray not pointing at the board */
    float aim_y = 0.005f; /* resting card face (board_pos y + quad bias) */
    if (s->hover >= 0 && s->hover < s->count) {
        int h = s->hover;
        aim_y = s->y[h] + s->lift[h] + card_flip_lift(s->angle[h]) + 0.005f;
    }
    float t = (aim_y - o[1]) / d[1];
    if (t < 0.0f || t > 100.0f)
        return false;
    *out = ame_v3_add(ame_v3_(o[0], o[1], o[2]),
                      ame_v3_scale(ame_v3_(d[0], d[1], d[2]), t));
    return true;
}

/* the cursor cone's pose from its aim spot - shared by the draw and the
 * shadow soup so they can never disagree. The cone stands off along the
 * SURFACE normal (world +Y for the table or a flat card): on a tilted
 * card a vertical cone would sink behind the face and never be seen,
 * and its shadow would not land on the face either. */
static void cursor_cone_pose(const mem_snap *s, const ame_v3 *spot,
                             ame_v3 *apex, ame_v3 *bc, float *r,
                             ame_v3 *axis) {
    bool hot = s->hover >= 0;
    *r = hot ? 0.09f : 0.055f;
    float ch = hot ? 0.30f : 0.20f;   /* cone height */
    *axis = ame_v3_(0, 1, 0);
    if (hot) {
        float fp[3], fn[3];
        card_face_plane(s, s->hover, fp, fn);
        *axis = ame_v3_(fn[0], fn[1], fn[2]);
    }
    *apex = ame_v3_add(*spot, ame_v3_scale(*axis, 0.02f));
    *bc = ame_v3_add(*apex, ame_v3_scale(*axis, ch));
}

/* ring point k of the cone's base - shared likewise. The ring lies in
 * the plane perpendicular to the cone axis. */
static ame_v3 cursor_cone_ring(const ame_v3 *bc, float r, int k,
                               const ame_v3 *axis) {
    const int N = 8;
    ame_v3 up = fabsf(axis->y) > 0.9f ? ame_v3_(1, 0, 0) : ame_v3_(0, 1, 0);
    ame_v3 e1 = ame_v3_norm(ame_v3_cross(up, *axis));
    ame_v3 e2 = ame_v3_cross(*axis, e1);
    float a = (float)k * (2.0f * (float)AME_PI / N);
    return ame_v3_add(*bc, ame_v3_add(ame_v3_scale(e1, cosf(a) * r),
                                      ame_v3_scale(e2, sinf(a) * r)));
}

/* in-scene SOFTWARE CURSOR: a shaded CONE pointing down at the cards
 * under the mouse. */
static void draw_cursor(const mem_snap *s) {
    ame_v3 p;
    if (!cursor_spot(s, &p))
        return;
    bool hot = s->hover >= 0;
    float r;
    ame_v3 apex, bc, axis;
    cursor_cone_pose(s, &p, &apex, &bc, &r, &axis);
    const int N = 8;
    for (int k = 0; k < N; k++) {
        ame_v3 b0 = cursor_cone_ring(&bc, r, k, &axis);
        ame_v3 b1 = cursor_cone_ring(&bc, r, k + 1, &axis);
        ame_v3 n = ame_v3_norm(ame_v3_cross(ame_v3_sub(b0, apex),
                                            ame_v3_sub(b1, apex)));
        /* engine-lit: amber when hot, dark bronze when idle */
        float tint[4];
        if (hot) { tint[0] = 1.0f; tint[1] = 0.75f; tint[2] = 0.30f; tint[3] = 1; }
        else     { tint[0] = 0.9f; tint[1] = 0.75f; tint[2] = 0.55f; tint[3] = 1; }
        float q0[3] = { apex.x, apex.y, apex.z };
        float q1[3] = { b0.x, b0.y, b0.z };
        float q2[3] = { b1.x, b1.y, b1.z };
        ame_rp_pass_frame lit = { g_lit_pass };
        rp_pass_begin(&lit);
        rp_set_lit(1);
        rp_set_normal((float[3]){ n.x, n.y, n.z });
        rp_push_tri(&(ame_rp_tri){ .tex = rp_white_texture(),
            .p0 = { q0[0], q0[1], q0[2] }, .p1 = { q1[0], q1[1], q1[2] },
            .p2 = { q2[0], q2[1], q2[2] }, .u0 = 0, .v0 = 0, .u1 = 1,
            .v1 = 1, .tint = { tint[0], tint[1], tint[2], tint[3] },
            .layer = 40 });
        rp_set_lit(0);
    }
}

static void take_screenshot(int w, int h) {
    static uint8_t px[1280 * 720 * 4];
    if (!rp_read_pixels(px, w, h)) {
        ame_log(AME_LOG_ERROR, "memory_game: screenshot read failed");
        return;
    }
    if (stbi_write_png(g_shot_path, w, h, 4, px, w * 4))
        ame_log(AME_LOG_INFO, "memory_game: screenshot -> %s", g_shot_path);
    else
        ame_log(AME_LOG_ERROR, "memory_game: screenshot write failed");
}

/* --- Stage 2 particles: single-pass billboards -------------------
 * PURE FUNCTION OF THE SNAPSHOT: every effect is a closed-form
 * trajectory parameterized by SIM time (matched_at / over_t), so the
 * rendered frame depends only on the sim state - never on display
 * timing. Screenshots/replays stay byte-deterministic even with
 * effects on screen (AME_AUTOPLAY captures prove it). The scratch
 * pool is REBUILT each frame; pt_draw handles billboarding/fade. */
static ame_particles PT;

/* linear-damping closed form:  v(a) = v0*(1-k a)
 *                              p(a) = o + v0 (a - k a^2/2) + g a^2/2 */
static void fx_burst(const mem_snap *s, int i) {
    float age0 = s->sim_t - s->matched_at[i];
    const float T = 0.9f, k = 0.9f, gy = -1.7f;
    if (!(age0 >= 0.0f && age0 < T))
        return;
    float cx = s->x[i], cz = s->z[i];
    for (int j = 0; j < 26; j++) {
        float a = (float)j * 2.399963f + (float)i * 0.7f;
        float sp = 0.55f + 0.45f * (float)((i * 7 + j * 13) % 16) / 15.0f;
        float ttl = 0.7f + 0.3f * sp;
        float v0[3] = { cosf(a) * sp, 0.9f + 0.5f * sp, sinf(a) * sp };
        float age = age0;
        if (age > ttl)
            continue;
        float px2 = cx + v0[0] * (age - k * age * age * 0.5f);
        float py2 = 0.12f + v0[1] * (age - k * age * age * 0.5f)
                  + 0.5f * gy * age * age;
        float pz2 = cz + v0[2] * (age - k * age * age * 0.5f);
        uint8_t c0[4] = { 120, 235, 150, 235 };
        uint8_t c1[4] = { 40, 160, 90, 0 };
        pt_spawn(&PT, px2, py2, pz2, v0[0], v0[1], v0[2],
                 ttl - age, 0.09f, 0.01f, c0, c1);
    }
}

static void fx_confetti(const mem_snap *s) {
    if (s->phase != (int)MEM_PHASE_OVER || s->over_t <= 0.0f)
        return;
    float over_age = s->sim_t - s->over_t;
    if (over_age < 0.0f)
        return;
    const float k = 0.35f, gy = -1.7f;
    static const uint8_t pal[4][4] = {
        { 255, 120, 90, 235 }, { 120, 200, 255, 235 },
        { 255, 210, 90, 235 }, { 170, 120, 255, 235 },
    };
    int n = (int)(over_age / 0.02f); /* one confetto per sim 20 ms */
    if (n > 90)
        n = 90;
    for (int j = 0; j < n; j++) {
        float age = over_age - 0.02f * (float)j;
        const float ttl = 1.6f;
        if (age >= ttl)
            continue;
        int h = (j * 31 + (int)s->over_t) % 97;
        float v0[3] = { 0.06f * (h % 5 - 2), -0.5f, 0.06f * (h % 3 - 1) };
        float px2 = -2.2f + 4.4f * (float)(h % 97) / 96.0f
                  + v0[0] * (age - k * age * age * 0.5f);
        float py2 = 2.6f + v0[1] * (age - k * age * age * 0.5f)
                  + 0.5f * gy * age * age;
        float pz2 = -1.6f + 3.2f * (float)(h % 61) / 60.0f
                  + v0[2] * (age - k * age * age * 0.5f);
        uint8_t c1[4] = { pal[h % 4][0], pal[h % 4][1], pal[h % 4][2], 0 };
        pt_spawn(&PT, px2, py2, pz2, v0[0], v0[1], v0[2], ttl - age,
                 0.075f, 0.03f, pal[h % 4], c1);
    }
}

static void particle_effects(const mem_snap *s) {
    pt_reset(&PT);
    for (int i = 0; i < s->count; i++)
        if (s->matched[i])
            fx_burst(s, i);
    fx_confetti(s);
}

int app_render(void) {
    /* seqlock copy-out (external-review race fix): render owns this
     * private copy for the whole frame at any publish rate; if every
     * copy attempt overlapped a publish we keep last frame's copy -
     * never torn, never a dead pointer. */
    static mem_snap frame;
    (void)mem_snap_latest_copy(&SNAP, &frame);
    const mem_snap *s = &frame;
    particle_effects(s);
    rp_begin_frame();

    float tw = GRID_COLS * (CARD_W + GAP) + 1.0f;
    float td = GRID_ROWS * (CARD_H + GAP) + 1.0f;
    float t0[3] = { -tw * 0.5f, 0, -td * 0.5f };
    float t1[3] = { tw * 0.5f, 0, -td * 0.5f };
    float t2[3] = { tw * 0.5f, 0, td * 0.5f };
    float t3[3] = { -tw * 0.5f, 0, td * 0.5f };
    float table_tint[4] = { 0.16f, 0.19f, 0.26f, 1.0f };
    ame_rp_pass_frame lit = { g_lit_pass };
    rp_pass_begin(&lit);
    rp_set_lit(1);
    rp_set_normal((float[3]){ 0.0f, 1.0f, 0.0f });
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { t0[0], t0[1], t0[2] },
        .p1 = { t1[0], t1[1], t1[2] },
        .p2 = { t2[0], t2[1], t2[2] },
        .p3 = { t3[0], t3[1], t3[2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { table_tint[0], table_tint[1], table_tint[2],
                  table_tint[3] },
        .layer = 0 });
    rp_set_lit(0);

    /* card shadows: project the card quads onto the table (vshadow) and
     * blend the soft field over it. The field quad is the table rect at
     * +3mm; the depth test keeps it off the cards (the batch sorts
     * textured quads after the white ones, so it lands LAST and the
     * cards' depth already masks them). The field's basis for rn=+Y is
     * bu=+x, bv=-z (vshadow.h), so the quad's v axis runs +z -> -z. */
    if (g_vsh && g_vsh_tex >= 0) {
        ame_vshadow_clear(g_vsh);
        for (int i = 0; i < s->count; i++) {
            float c[4][3];
            card_corners(s, i, c);
            ame_vshadow_add_tri(g_vsh, c[0], c[1], c[2]);
            ame_vshadow_add_tri(g_vsh, c[0], c[2], c[3]);
        }
        static const float sc[3] = { 0, 0, 0 };
        if (ame_vshadow_build(g_vsh)
            && ame_vshadow_field(g_vsh, VSH_FIELD, VSH_FIELD, tw * 0.5f,
                                 td * 0.5f, sc, g_vsh_cov)) {
            rp_update_texture(g_vsh_tex, g_vsh_cov, VSH_FIELD, VSH_FIELD, 1);
            rp_push_quad(&(ame_rp_quad){ .tex = g_vsh_tex,
                .p0 = { -tw * 0.5f, 0.003f, td * 0.5f },
                .p1 = { tw * 0.5f, 0.003f, td * 0.5f },
                .p2 = { tw * 0.5f, 0.003f, -td * 0.5f },
                .p3 = { -tw * 0.5f, 0.003f, -td * 0.5f },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0.05f, 0.05f, 0.08f, 0.5f }, .layer = 5 });
        }
    }

    /* The cursor cone's shadow lands on every surface under it. One
     * field per receiving plane: the TABLE (drawn just above the table
     * AND any flat card resting on it) and, for cards lifted or
     * mid-flip near the cone, each card's LIVE FACE plane - so moving
     * cards catch the shadow exactly like stationary ones. (The old
     * single quad rode one horizontal plane at the spot height: it
     * sliced straight through a flipping card and vanished under a
     * lifted one.) Each face field is projected onto that face's own
     * plane along the same key light, remapped through
     * ame_vshadow_basis() and clamped to the card rectangle. */
    static int face_slots;
    face_slots = 0;
    if (g_vsh_cur && g_vsh_cur_tex >= 0) {
        /* PERF: every field below is a 256x256 raster (~57 us of CPU)
         * plus a 256KB coverage upload, so a scene that did not move
         * must not pay for them again. The shadow quads are a pure
         * function of the mouse, the camera's ray state and the
         * snapshot; on a bit-identical input signature the previous
         * frame's quads are simply pushed again (same order: table,
         * then faces). The signature is deliberately over-inclusive -
         * every live card's pose participates even when far from the
         * cone - so a cache hit can never render a stale shadow. */
        enum { VSH_SIG_N = 4 + 5 * MEM_MAX_CARDS + 18 };
        typedef struct {
            int valid, table_pushed, nfaces;
            float sig[VSH_SIG_N];
            ame_rp_quad q_table;
            ame_rp_quad q_face[3];
        } vsh_frame_cache;
        static vsh_frame_cache fc;
        float sig[VSH_SIG_N];
        int ns = 0;
        {
            float mx, my;
            in_mouse_pos(&mx, &my);
            sig[ns++] = mx;
            sig[ns++] = my;
            sig[ns++] = (float)s->hover;
            sig[ns++] = (float)s->count;
            for (int i = 0; i < MEM_MAX_CARDS; i++) {
                int live = i < s->count;
                sig[ns++] = live ? s->x[i] : 0.0f;
                sig[ns++] = live ? s->y[i] : 0.0f;
                sig[ns++] = live ? s->z[i] : 0.0f;
                sig[ns++] = live ? s->angle[i] : 0.0f;
                sig[ns++] = live ? s->lift[i] : 0.0f;
            }
            for (int i = 0; i < 16; i++)
                sig[ns++] = CAM.vp_inv.m[i];
            sig[ns++] = (float)CAM.vw;
            sig[ns++] = (float)CAM.vh;
        }
        ame_v3 spot;
        bool have_spot = cursor_spot(s, &spot);
        bool vsh_hit = have_spot && fc.valid && ns == VSH_SIG_N
                       && !memcmp(fc.sig, sig, sizeof sig);
        if (vsh_hit) {
            if (fc.table_pushed)
                rp_push_quad(&fc.q_table);
            for (int i = 0; i < fc.nfaces; i++)
                rp_push_quad(&fc.q_face[i]);
        }
        if (have_spot && !vsh_hit) {
            float r;
            ame_v3 apex, bc, axis;
            cursor_cone_pose(s, &spot, &apex, &bc, &r, &axis);
            float ap[3] = { apex.x, apex.y, apex.z };
            float c0[3] = { bc.x, bc.y, bc.z };

            /* the shared caster: the closed cone shell (8 sides + the
             * base cap), the exact geometry draw_cursor shows. The
             * module keeps the projected union's boundary and gives
             * each silhouette edge its travel-scaled width (raytraced
             * reference: tools/vsh_ray.c, tests/test_vshadow_rt.c) - a
             * hard contact point at the tip, softening up the body. */
#define CURSOR_CONE_SOUP()                                                     \
            do {                                                               \
                for (int k = 0; k < 8; k++) {                                  \
                    ame_v3 b0 = cursor_cone_ring(&bc, r, k, &axis);           \
                    ame_v3 b1 = cursor_cone_ring(&bc, r, k + 1, &axis);       \
                    float t1[3] = { b0.x, b0.y, b0.z };                        \
                    float t2[3] = { b1.x, b1.y, b1.z };                        \
                    ame_vshadow_add_tri(g_vsh_cur, ap, t1, t2);                \
                    ame_vshadow_add_tri(g_vsh_cur, c0, t1, t2);                \
                }                                                              \
            } while (0)

            /* --- surface 0: the table plane ---------------------- */
            static const float table_n[3] = { 0, 1, 0 };
            static const float table_p[3] = { 0, 0, 0 };
            ame_vshadow_receiver(g_vsh_cur, table_p, table_n);
            float bu[3], bv[3];
            ame_vshadow_basis(g_vsh_cur, bu, bv);
            const float ctr[3] = { spot.x, 0, spot.z };
            /* Window = the TABLE RECT projected into the field basis
             * around ctr, clipped to the field span. The u/v bounds are
             * spot-centred, so the rect edges must be re-centred too:
             * clamping to +/-tw/2 directly let the quad hang off the
             * table edge over the void whenever the cone stood within
             * half a field of a border (the pre-port code clamped the
             * world-space window around the spot and was right). The
             * window is computed BEFORE the raster: an empty window
             * skips the field and the upload entirely. */
            float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
            for (int k = 0; k < 4; k++) {
                float cx = (k & 1) ? tw * 0.5f : -tw * 0.5f;
                float cz = (k & 2) ? td * 0.5f : -td * 0.5f;
                float e[3] = { cx - ctr[0], -ctr[1], cz - ctr[2] };
                float uu = e[0] * bu[0] + e[1] * bu[1] + e[2] * bu[2];
                float vv = e[0] * bv[0] + e[1] * bv[1] + e[2] * bv[2];
                if (uu < u0) u0 = uu;
                if (uu > u1) u1 = uu;
                if (vv < v0) v0 = vv;
                if (vv > v1) v1 = vv;
            }
            if (u0 < -VSH_CUR_HALF) u0 = -VSH_CUR_HALF;
            if (u1 > VSH_CUR_HALF) u1 = VSH_CUR_HALF;
            if (v0 < -VSH_CUR_HALF) v0 = -VSH_CUR_HALF;
            if (v1 > VSH_CUR_HALF) v1 = VSH_CUR_HALF;
            fc.table_pushed = 0;
            if (u0 < u1 && v0 < v1) {
                ame_vshadow_clear(g_vsh_cur);
                CURSOR_CONE_SOUP();
                if (ame_vshadow_build(g_vsh_cur)
                    && ame_vshadow_field(g_vsh_cur, VSH_FIELD_CUR,
                                         VSH_FIELD_CUR, VSH_CUR_HALF,
                                         VSH_CUR_HALF, ctr,
                                         g_vsh_cur_cov)) {
                    rp_update_texture(g_vsh_cur_tex, g_vsh_cur_cov,
                                      VSH_FIELD_CUR, VSH_FIELD_CUR, 1);
                    /* one quad 8mm over the table: it also lies 3mm over
                     * every FLAT card resting there (their faces are at
                     * y=0.005), so the shadow reads on table and cards
                     * alike; lifted cards are occluded by depth and get
                     * their own face field below. UV-remapped to the
                     * surviving slice of the window. */
                    float qy = 0.008f;
                    float span = 2.0f * VSH_CUR_HALF;
                    float pc[4][2] = { { u0, v0 }, { u1, v0 }, { u1, v1 },
                                       { u0, v1 } };
                    ame_rp_quad q = { .tex = g_vsh_cur_tex,
                        .tint = { 0.05f, 0.05f, 0.08f, 0.5f }, .layer = 6 };
                    float *qc[4] = { q.p0, q.p1, q.p2, q.p3 };
                    for (int k = 0; k < 4; k++) {
                        qc[k][0] = ctr[0] + bu[0] * pc[k][0]
                                        + bv[0] * pc[k][1];
                        qc[k][1] = qy;
                        qc[k][2] = ctr[2] + bu[2] * pc[k][0]
                                        + bv[2] * pc[k][1];
                    }
                    q.u0 = (u0 + VSH_CUR_HALF) / span;
                    q.v0 = (v0 + VSH_CUR_HALF) / span;
                    q.u1 = (u1 + VSH_CUR_HALF) / span;
                    q.v1 = (v1 + VSH_CUR_HALF) / span;
                    rp_push_quad(&q);
                    fc.q_table = q;
                    fc.table_pushed = 1;
                }
            }

            /* --- surfaces 1..3: nearby card faces that diverge from
             * the table plane (hover lift or mid-flip) -------------- */
            for (int i = 0; i < s->count && face_slots < 3; i++) {
                float a = s->angle[i] * (float)AME_PI / 180.0f;
                float sa = sinf(a);
                float lift = s->lift[i] + card_flip_lift(s->angle[i]);
                bool diverging = fabsf(sa) > 0.02f || lift > 0.01f;
                if (!diverging)
                    continue; /* flat card: the table quad covers it */
                float dx = s->x[i] - spot.x, dz = s->z[i] - spot.z;
                if (dx * dx + dz * dz > 1.3f * 1.3f)
                    continue; /* outside the cone shadow's reach */
                /* the card's live face plane: centre + up-facing normal */
                float fpt[3], fn[3];
                card_face_plane(s, i, fpt, fn);
                ame_vshadow_receiver(g_vsh_cur, fpt, fn);
                ame_vshadow_basis(g_vsh_cur, bu, bv);
                /* window centred on the spot's projection into the
                 * face plane, clamped to the card rectangle */
                float sp[3] = { spot.x - fpt[0], spot.y - fpt[1],
                                spot.z - fpt[2] };
                float dn = sp[0] * fn[0] + sp[1] * fn[1] + sp[2] * fn[2];
                float scp[3] = { spot.x - fn[0] * dn, spot.y - fn[1] * dn,
                                 spot.z - fn[2] * dn };
                float corners[4][3];
                card_corners(s, i, corners);
                float fu0 = 1e9f, fu1 = -1e9f, fv0 = 1e9f, fv1 = -1e9f;
                for (int k = 0; k < 4; k++) {
                    float e[3] = { corners[k][0] - scp[0],
                                   corners[k][1] - scp[1],
                                   corners[k][2] - scp[2] };
                    float uu = e[0] * bu[0] + e[1] * bu[1] + e[2] * bu[2];
                    float vv = e[0] * bv[0] + e[1] * bv[1] + e[2] * bv[2];
                    if (uu < fu0) fu0 = uu;
                    if (uu > fu1) fu1 = uu;
                    if (vv < fv0) fv0 = vv;
                    if (vv > fv1) fv1 = vv;
                }
                if (fu0 < -VSH_CUR_HALF) fu0 = -VSH_CUR_HALF;
                if (fu1 > VSH_CUR_HALF) fu1 = VSH_CUR_HALF;
                if (fv0 < -VSH_CUR_HALF) fv0 = -VSH_CUR_HALF;
                if (fv1 > VSH_CUR_HALF) fv1 = VSH_CUR_HALF;
                if (!(fu0 < fu1 && fv0 < fv1))
                    continue; /* face outside the field span: no cost */
                ame_vshadow_clear(g_vsh_cur);
                CURSOR_CONE_SOUP();
                if (!(ame_vshadow_build(g_vsh_cur)
                      && ame_vshadow_field(g_vsh_cur, VSH_FIELD_CUR,
                                           VSH_FIELD_CUR, VSH_CUR_HALF,
                                           VSH_CUR_HALF, scp,
                                           g_vsh_face_cov[face_slots])))
                    continue;
                rp_update_texture(g_vsh_face_tex[face_slots],
                                  g_vsh_face_cov[face_slots],
                                  VSH_FIELD_CUR, VSH_FIELD_CUR, 1);
                float span = 2.0f * VSH_CUR_HALF;
                float pc[4][2] = { { fu0, fv0 }, { fu1, fv0 }, { fu1, fv1 },
                                   { fu0, fv1 } };
                ame_rp_quad q = {
                    .tex = g_vsh_face_tex[face_slots],
                    .tint = { 0.05f, 0.05f, 0.08f, 0.5f },
                    .layer = 11 };
                float *qc[4] = { q.p0, q.p1, q.p2, q.p3 };
                for (int k = 0; k < 4; k++) {
                    qc[k][0] = scp[0] + bu[0] * pc[k][0]
                                    + bv[0] * pc[k][1] + fn[0] * 0.003f;
                    qc[k][1] = scp[1] + bu[1] * pc[k][0]
                                    + bv[1] * pc[k][1] + fn[1] * 0.003f;
                    qc[k][2] = scp[2] + bu[2] * pc[k][0]
                                    + bv[2] * pc[k][1] + fn[2] * 0.003f;
                }
                q.u0 = (fu0 + VSH_CUR_HALF) / span;
                q.v0 = (fv0 + VSH_CUR_HALF) / span;
                q.u1 = (fu1 + VSH_CUR_HALF) / span;
                q.v1 = (fv1 + VSH_CUR_HALF) / span;
                rp_push_quad(&q);
                fc.q_face[face_slots] = q;
                face_slots++;
            }
#undef CURSOR_CONE_SOUP
            fc.valid = 1;
            fc.nfaces = face_slots;
            memcpy(fc.sig, sig, sizeof sig);
        }
    }

    for (int i = 0; i < s->count; i++)
        card_quad(s, i, 10);

    /* card face symbols: PIXEL ink printed ON the card plane, glued to
     * the face (same flip transform, recomputed from the live angle
     * every frame). PERMANENT: no reveal gate, no spawn - the print is
     * part of the card at all times and rotates with it through every
     * flip. Visibility is physical, not logical: face down, the print
     * sits 0.012 units BEHIND the card plane (pose normal flips with
     * the face) and the depth test hides it, exactly like real ink on
     * card stock. UI pass (0). */
    ame_rp_pass_frame ui = { 0 };
    rp_pass_begin(&ui);
    for (int i = 0; i < s->count; i++) {
        if (s->pair[i] < (uint32_t)pair_layout_count) {
            /* physical backface cull of the PRINT only: ink lives on the
             * face plane, so it is visible exactly while the face normal
             * points at the camera (face down or mid-flip away: the card
             * stock occludes its own print, no logical reveal gate). */
            float a = s->angle[i] * (float)AME_PI / 180.0f;
            float ny = -cosf(a), nz = sinf(a);
            float vy = CAM.pos.y
                       - (s->y[i] + s->lift[i]
                          + card_flip_lift(s->angle[i]));
            float vz = CAM.pos.z - s->z[i];
            if (ny * vy + nz * vz <= 0.0f)
                continue;
            const ame_text_layout *l = &pair_layout[s->pair[i]];
            float pose[16];
            card_label_pose(s, i, l, pose);
            ame_text_draw(&(ame_text_draw_arg){
                .layout = l,
                .pose = pose,                    /* .x/.y ignored when set */
                .tint = { 0.12f, 0.12f, 0.16f, 1.0f },
                .layer = 20,
                .face = AME_FONT_PIXEL,
            });
        }
    }

    /* scoreboard: in-scene billboard above the far table edge.
     * PIXEL face, same as the card labels: the settled memory contract
     * is crisp PIXEL ink printed on the face (no SMOOTH/hires on tilted
     * quads). The face is passed at each draw below - this used to be a
     * text_set_font call INSIDE the frame, which restyled every later
     * draw in the process (state-audit.txt #2). */
    char line[96];
    const char *left = "P1", *right = "P2";
    const char *phase_txt;
    if (s->online && s->you < 2) {
        if (s->you == 0)
            left = "YOU";
        else
            right = "YOU";
    }
    if (s->online && s->srv_gone)
        phase_txt = "server closed";
    else if (s->online && s->opp_left)
        phase_txt = "opponent left";
    else if (s->winner == -2)
        phase_txt = s->online
            ? (s->turn == s->you ? "YOUR turn" : "opponent turn")
            : (s->turn == 0 ? "P1 turn" : "P2 turn");
    else if (s->winner == -1)
        phase_txt = "TIE!";
    else if (s->online)
        phase_txt = s->winner == s->you ? "YOU WIN!" : "YOU LOSE";
    else
        phase_txt = s->winner == 0 ? "P1 WINS!" : "P2 WINS!";
    snprintf(line, sizeof line, "%s %d   %s   %s %d", left, s->score[0],
             phase_txt, right, s->score[1]);
    ame_text_layout l = { 0 };
    text_layout(line, 0, AME_TEXT_ALIGN_C, 0.9f, AME_FONT_PIXEL , &l);
    float pose[16];
    billboard_pose(pose, 0, 0.55f, -td * 0.5f - 0.6f, 0.011f);
    ame_text_draw(&(ame_text_draw_arg){
        .layout = &l, .pose = pose,
        .tint = { 1.0f, 1.0f, 1.0f, 1.0f },
        .layer = 30, .face = AME_FONT_PIXEL,
    });

    if (s->winner != -2) {
        ame_text_layout l2 = { 0 };
        text_layout(s->online ? "click for rematch" : "click to play again",
                    0, AME_TEXT_ALIGN_C, 0.6f, AME_FONT_PIXEL , &l2);
        float pose2[16];
        billboard_pose(pose2, 0, 0.38f, -td * 0.5f - 1.15f, 0.008f);
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &l2, .pose = pose2,
            .tint = { 0.7f, 0.7f, 0.75f, 1.0f },
            .layer = 31, .face = AME_FONT_PIXEL,
        });
    }

    /* match bursts + win confetti (unlit single-pass billboards) */
    pt_draw(&PT, &CAM, rp_white_texture(), 30);

    draw_cursor(s);

    rp_end_frame();
    if (g_shot_frames_left > 0) {
        g_shot_frames_left--;
        if (g_shot_frames_left == 0) {
            take_screenshot(CAM.vw, CAM.vh);
            ame_request_quit();
        }
    }
    return 0;
}

void app_quit(void) {
    if (g_online && CLI_FD >= 0) {
        mem_net_send(CLI_FD, MEM_MSG_QUIT, 0, 0, 0, NULL, 0);
        mem_net_close(CLI_FD);
        CLI_FD = -1;
    }
    ame_cursor_visible(true);
}
