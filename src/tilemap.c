/* ame-next — Tiled .tmj tilemap loader + single-batch tile renderer.
 *
 * SPACES (coords.txt): the .tmj is authored tile_row_down (row 0 = TOP); the
 * draw places rows into world_y_up, so row 0 is the HIGHEST row on screen.
 *
 * Ported in spirit from A-Monogoose-Engine's tilemap.c (same minimal
 * JSON subset), C23, fixed pools, no SDL in the parser. */
#include "ame/tilemap.h"
#include "ame/fs.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ame/render.h"

/* --- minimal JSON subset helpers (bounded objects, ints, int arrays) ----- */

static char *read_file_all(const char *path, size_t *len_out) {
    FILE *f = ame_fs_fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    if (len <= 0 || len > (64L << 20)) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *data = malloc((size_t)len + 1);
    if (!data) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(data, 1, (size_t)len, f);
    fclose(f);
    if (rd != (size_t)len) {
        free(data);
        return NULL;
    }
    data[len] = '\0';
    if (len_out)
        *len_out = (size_t)len;
    return data;
}

static const char *skip_ws(const char *p, const char *end) {
    while (p < end && isspace((unsigned char)*p))
        p++;
    return p;
}

/* `p` points at the opening '"'. Returns pointer to the closing '"', or NULL. */
static const char *skip_str(const char *p, const char *end) {
    if (p >= end || *p != '"')
        return NULL;
    p++;
    while (p < end) {
        if (*p == '\\') {
            if (p + 1 >= end)
                return NULL;
            p += 2;
            continue;
        }
        if (*p == '"')
            return p;
        p++;
    }
    return NULL;
}

/* `open` points at '{' or '['. Returns pointer to its matching '}' or ']'. */
static const char *find_match(const char *open, const char *end) {
    if (!open || open >= end)
        return NULL;
    char o = *open;
    char c = (o == '{') ? '}' : (o == '[' ? ']' : '\0');
    if (!c)
        return NULL;
    int depth = 0;
    for (const char *p = open; p < end; p++) {
        if (*p == '"') {
            const char *s = skip_str(p, end);
            if (!s)
                return NULL;
            p = s;
        } else if (*p == o) {
            depth++;
        } else if (*p == c) {
            depth--;
            if (depth == 0)
                return p;
        }
    }
    return NULL;
}

/* Find top-level `key` inside object `[obj, obj_end]`. Returns pointer right
 * after ':' (start of value), or NULL. Never descends into nested objects or
 * arrays, and skips string literals safely. */
static const char *json_find_key_obj(const char *obj, const char *obj_end,
                                     const char *key) {
    if (!obj || !obj_end || obj >= obj_end || *obj != '{')
        return NULL;
    size_t klen = strlen(key);
    int depth = 0;
    const char *p = obj + 1;
    while (p < obj_end) {
        if (*p == '"') {
            const char *s = skip_str(p, obj_end);
            if (!s)
                return NULL;
            if (depth == 0 && (size_t)(s - (p + 1)) == klen
                && memcmp(p + 1, key, klen) == 0) {
                const char *q = skip_ws(s + 1, obj_end);
                if (q < obj_end && *q == ':')
                    return q + 1;
            }
            p = s + 1;
        } else if (*p == '{' || *p == '[') {
            depth++;
            p++;
        } else if (*p == '}' || *p == ']') {
            if (depth == 0)
                break;
            depth--;
            p++;
        } else {
            p++;
        }
    }
    return NULL;
}

static bool parse_i64_token(const char *p, const char *end, const char **next,
                            int64_t *out) {
    p = skip_ws(p, end);
    if (p >= end)
        return false;
    bool neg = false;
    if (*p == '-') {
        neg = true;
        p++;
    }
    if (p >= end || !isdigit((unsigned char)*p))
        return false;
    uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1u) : (uint64_t)INT64_MAX;
    uint64_t v = 0;
    while (p < end && isdigit((unsigned char)*p)) {
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (limit - d) / 10u)
            return false;
        v = v * 10u + d;
        p++;
    }
    if (next)
        *next = p;
    *out = neg ? (v == (uint64_t)INT64_MAX + 1u ? INT64_MIN : -(int64_t)v)
               : (int64_t)v;
    return true;
}

static bool json_int_obj(const char *obj, const char *obj_end, const char *key,
                         int *out) {
    const char *p = json_find_key_obj(obj, obj_end, key);
    if (!p)
        return false;
    int64_t v = 0;
    if (!parse_i64_token(p, obj_end, NULL, &v))
        return false;
    if (v < INT_MIN || v > INT_MAX)
        return false;
    *out = (int)v;
    return true;
}

/* parse the `[ ... ]` integer array value of `"data"` inside `[val, obj_end]` */
static bool json_layer_data(const char *val, const char *obj_end,
                            ame_tilemap_layer *out) {
    const char *arr = skip_ws(val, obj_end);
    if (arr >= obj_end || *arr != '[')
        return false;
    const char *arr_end = find_match(arr, obj_end);
    if (!arr_end)
        return false;
    const char *d = arr + 1;
    int idx = 0;
    while (d < arr_end) {
        while (d < arr_end && (isspace((unsigned char)*d) || *d == ','))
            d++;
        if (d >= arr_end)
            break;
        if (idx >= AME_TILEMAP_MAX_TILES)
            return false;
        int64_t v = 0;
        const char *nxt = NULL;
        if (!parse_i64_token(d, arr_end, &nxt, &v))
            return false;
        if (v < INT32_MIN || v > (int64_t)UINT32_MAX)
            return false;
        out->data[idx++] = (v >= 0) ? (int32_t)(uint32_t)v : (int32_t)v;
        d = nxt;
    }
    if ((int64_t)idx != (int64_t)out->width * (int64_t)out->height)
        return false; /* short or oversized layer */
    return true;
}

bool ame_tilemap_load_tmj(const char *path, ame_tilemap *out, char *err,
                          int err_len) {
    if (err && err_len > 0)
        err[0] = '\0';
    if (!path || !out)
        return false;
    memset(out, 0, sizeof *out);
    size_t json_len = 0;
    char *json = read_file_all(path, &json_len);
    if (!json) {
        if (err)
            snprintf(err, err_len, "cannot read %s", path);
        return false;
    }
    const char *json_end = json + json_len;
    const char *root = skip_ws(json, json_end);
    const char *root_end = (root < json_end && *root == '{')
                               ? find_match(root, json_end)
                               : NULL;
    if (!root_end) {
        free(json);
        if (err)
            snprintf(err, err_len, "missing/invalid map header");
        return false;
    }

    int w = 0, h = 0, tw = 0, th = 0;
    if (!json_int_obj(root, root_end, "width", &w)
        || !json_int_obj(root, root_end, "height", &h)
        || !json_int_obj(root, root_end, "tilewidth", &tw)
        || !json_int_obj(root, root_end, "tileheight", &th)
        || w <= 0 || h <= 0
        || (int64_t)w > AME_TILEMAP_MAX_TILES
        || (int64_t)h > AME_TILEMAP_MAX_TILES
        || (int64_t)w * (int64_t)h > AME_TILEMAP_MAX_TILES) {
        free(json);
        if (err)
            snprintf(err, err_len, "missing/invalid map header");
        return false;
    }
    out->width = w;
    out->height = h;
    out->tile_width = tw;
    out->tile_height = th;

    /* tileset (single): firstgid/columns/tilecount keys in first tileset */
    int firstgid = 1, columns = 0, tilecount = 0;
    const char *ts_val = json_find_key_obj(root, root_end, "tilesets");
    if (ts_val) {
        const char *ts_arr = skip_ws(ts_val, root_end);
        const char *ts_arr_end = (ts_arr < root_end && *ts_arr == '[')
                                     ? find_match(ts_arr, root_end)
                                     : NULL;
        if (ts_arr_end) {
            const char *ts_obj = skip_ws(ts_arr + 1, ts_arr_end);
            const char *ts_end = (ts_obj < ts_arr_end && *ts_obj == '{')
                                     ? find_match(ts_obj, ts_arr_end)
                                     : NULL;
            if (ts_end) {
                json_int_obj(ts_obj, ts_end, "firstgid", &firstgid);
                json_int_obj(ts_obj, ts_end, "columns", &columns);
                json_int_obj(ts_obj, ts_end, "tilecount", &tilecount);
            }
        }
    }
    out->tileset.firstgid = firstgid;
    out->tileset.columns = columns;
    out->tileset.tilecount = tilecount;

    /* layers: walk each object inside the top-level "layers" array */
    const char *lp = json_find_key_obj(root, root_end, "layers");
    if (!lp) {
        free(json);
        memset(out, 0, sizeof *out);
        if (err)
            snprintf(err, err_len, "no layers");
        return false;
    }
    const char *arr = skip_ws(lp, root_end);
    const char *arr_end = (arr < root_end && *arr == '[')
                              ? find_match(arr, root_end)
                              : NULL;
    if (!arr_end) {
        free(json);
        memset(out, 0, sizeof *out);
        if (err)
            snprintf(err, err_len, "layers not an array");
        return false;
    }
    const char *p = arr + 1;
    while (p < arr_end && out->layer_count < AME_TILEMAP_LAYERS) {
        while (p < arr_end && *p != '{')
            p++;
        if (p >= arr_end)
            break;
        const char *obj = p;
        const char *obj_end = find_match(obj, arr_end);
        if (!obj_end)
            break;
        int lw = 0, lh = 0;
        json_int_obj(obj, obj_end + 1, "width", &lw);
        json_int_obj(obj, obj_end + 1, "height", &lh);
        const char *data_val = json_find_key_obj(obj, obj_end + 1, "data");
        if (lw == w && lh == h && data_val) {
            ame_tilemap_layer *layer =
                &out->layer[out->layer_count];
            layer->width = lw;
            layer->height = lh;
            if (!json_layer_data(data_val, obj_end + 1, layer)) {
                int bad_layer = out->layer_count + 1;
                free(json);
                memset(out, 0, sizeof *out);
                if (err)
                    snprintf(err, err_len, "layer %d data bad", bad_layer);
                return false;
            }
            out->layer_count++;
        }
        p = obj_end + 1;
    }
    free(json);
    if (out->layer_count == 0) {
        memset(out, 0, sizeof *out);
        if (err)
            snprintf(err, err_len, "no tile layers parsed");
        return false;
    }
    return true;
}

int32_t ame_tilemap_gid(const ame_tilemap *tm, int layer, int x, int y) {
    if (!tm || layer < 0 || layer >= tm->layer_count)
        return 0;
    if (x < 0 || y < 0 || x >= tm->width || y >= tm->height)
        return 0;
    return tm->layer[layer].data[y * tm->width + x];
}

/* stable tint per gid when no atlas is registered (visible, cheap,
 * deterministic - like the original's colored quads) */
static void gid_tint(int32_t gid, float tint[4]) {
    uint32_t h = (uint32_t)gid * 2654435761u;
    tint[0] = 0.25f + 0.7f * ((h >> 0 & 0xFF) / 255.0f);
    tint[1] = 0.25f + 0.7f * ((h >> 8 & 0xFF) / 255.0f);
    tint[2] = 0.25f + 0.7f * ((h >> 16 & 0xFF) / 255.0f);
    tint[3] = 1.0f;
}

/* One run per visible row span, flushed through rp_push_sprite_run.
 * Static capacity: the run buffer is 512 rects and the function is not
 * re-entrant (same contract as the singleton renderer). */
static ame_rp_sprite tile_runbuf[512];

/* floor (ceil_up) with the result clamped to a safe int range BEFORE the
 * cast: the view span may be huge (or +-INFINITY), and (int)floor(huge)
 * is undefined behaviour. Clamped well past any legal map extent. */
static int tile_ibound(float v, bool ceil_up) {
    double f = ceil_up ? ceil((double)v) : floor((double)v);
    if (f < -1048576.0) return -1048576;
    if (f > 1048576.0) return 1048576;
    return (int)f;
}

int ame_tilemap_draw(const ame_tilemap *tm, int tex, float ox, float oy,
                     float layer_z) {
    /* The historical entry point: everything is visible. INFINITY would
     * do, but the culled bounds math guards non-finite explicitly, so the
     * wrapper just passes the widest finite span fp32 can hold. */
    return ame_tilemap_draw_culled(tm, tex, ox, oy, layer_z,
                                   -3.4e38f, -3.4e38f, 3.4e38f, 3.4e38f);
}

int ame_tilemap_draw_culled(const ame_tilemap *tm, int tex, float ox,
                            float oy, float layer_z, float vx0, float vy0,
                            float vx1, float vy1) {
    if (!tm || !(vx1 > vx0) || !(vy1 > vy0))
        return 0;
    bool atlas = tm->tileset.tilecount > 0 && tm->tileset.columns > 0
                 && tex > 0;
    float tw = (float)tm->tile_width;
    float th = (float)tm->tile_height;
    if (!(tw > 0) || !(th > 0))
        return 0;
    int pushed = 0;
    for (int l = 0; l < tm->layer_count; l++) {
        int h = tm->layer[l].height;
        int w = tm->layer[l].width;
        /* STRICT overlap: the cell rect is half-open [px, px+tw) x
         * [py, py+th); a cell that merely touches a view edge from the
         * outside is skipped (header contract, pinned by tests). Rows run
         * DOWN from row 0 at oy: row y sits in [oy-(y+1)*th, oy-y*th).
         * floor/ceil give the exact integer span for these inequalities. */
        int y_start = 0, y_end = h, x_lo = 0, x_hi = w;
        y_start = tile_ibound((oy - vy1) / th, false);
        if (y_start < 0) y_start = 0;
        y_end = tile_ibound((oy - vy0) / th, true);
        if (y_end > h) y_end = h;
        x_lo = tile_ibound((vx0 - ox) / tw, false);
        if (x_lo < 0) x_lo = 0;
        x_hi = tile_ibound((vx1 - ox) / tw, true);
        if (x_hi > w) x_hi = w;
        for (int y = y_start; y < y_end; y++) {
            float y0 = oy - (float)(y + 1) * th;
            int run = 0;
            for (int x = x_lo; x < x_hi; x++) {
                int32_t gid = tm->layer[l].data[y * w + x];
                if (gid == 0)
                    continue; /* empty cell */
                float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
                float tint[4] = { 1, 1, 1, 1 };
                if (atlas) {
                    int local = (int)gid - tm->tileset.firstgid;
                    if (local < 0 || local >= tm->tileset.tilecount)
                        continue;
                    int cx = local % tm->tileset.columns;
                    int cy = local / tm->tileset.columns;
                    int rows = (tm->tileset.tilecount
                                + tm->tileset.columns - 1)
                               / tm->tileset.columns;
                    u0 = (float)cx / tm->tileset.columns;
                    u1 = (float)(cx + 1) / tm->tileset.columns;
                    v0 = 1.0f - (float)(cy + 1) / rows; /* v down */
                    v1 = 1.0f - (float)cy / rows;
                } else {
                    gid_tint(gid, tint);
                }
                /* DESIGNATED INIT: zero-fills z and rot so the NEXT field
                 * added to ame_rp_sprite defaults to 0 here instead of
                 * becoming uninitialised stack garbage (the -O2-only
                 * rotated-tilemap failure; see the history in docs/tilemap.txt). */
                tile_runbuf[run++] = (ame_rp_sprite){
                    .tex = tex,
                    .x = ox + (float)x * tw,
                    .y = y0,
                    .w = tw,
                    .h = th,
                    .u0 = u0, .v0 = v0, .u1 = u1, .v1 = v1,
                    .tint = { tint[0], tint[1], tint[2], tint[3] },
                    .layer = layer_z + (float)l,
                };
                if (run == (int)(sizeof tile_runbuf / sizeof tile_runbuf[0])) {
                    pushed += rp_push_sprite_run(tex, layer_z + (float)l,
                                                 tile_runbuf, run);
                    run = 0;
                }
            }
            if (run > 0)
                pushed += rp_push_sprite_run(tex, layer_z + (float)l,
                                             tile_runbuf, run);
        }
    }
    return pushed;
}
