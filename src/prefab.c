#include <ame/mesh.h>
#include <ame/prefab.h>

#include <string.h>

enum { AME_PREFAB_MAX = 64 };

typedef struct {
    const char *key;
    ame_prefab_fn fn;
    void *user;
    int is_prefix;
} ame_prefab_entry;

static ame_prefab_entry g_reg[AME_PREFAB_MAX];
static int g_n;

void ame_prefab_reset(void)
{
    g_n = 0;
    memset(g_reg, 0, sizeof g_reg);
}

static int register_key(const char *key, ame_prefab_fn fn, void *user,
                        int is_prefix)
{
    if (!key || !key[0] || !fn || g_n >= AME_PREFAB_MAX) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "prefab register");
        return -1;
    }
    for (int i = 0; i < g_n; i++)
        if (g_reg[i].key && g_reg[i].is_prefix == is_prefix
            && strcmp(g_reg[i].key, key) == 0) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "prefab '%s' twice", key);
            return -1;
        }
    g_reg[g_n].key = key;
    g_reg[g_n].fn = fn;
    g_reg[g_n].user = user;
    g_reg[g_n].is_prefix = is_prefix;
    g_n++;
    return 0;
}

int ame_prefab_register(const char *name, ame_prefab_fn fn, void *user)
{
    return register_key(name, fn, user, 0);
}

int ame_prefab_register_prefix(const char *prefix, ame_prefab_fn fn,
                               void *user)
{
    return register_key(prefix, fn, user, 1);
}

static const ame_prefab_entry *find(const char *object_name)
{
    if (!object_name)
        return NULL;
    for (int i = 0; i < g_n; i++) /* exact beats every prefix */
        if (g_reg[i].key && !g_reg[i].is_prefix
            && strcmp(g_reg[i].key, object_name) == 0)
            return &g_reg[i];
    const ame_prefab_entry *best = NULL;
    size_t best_len = 0;
    for (int i = 0; i < g_n; i++) {
        if (!g_reg[i].key || !g_reg[i].is_prefix)
            continue;
        size_t kl = strlen(g_reg[i].key);
        if (kl > best_len && strncmp(object_name, g_reg[i].key, kl) == 0) {
            best = &g_reg[i];
            best_len = kl;
        }
    }
    return best;
}

const char *ame_prefab_match(const char *object_name)
{
    const ame_prefab_entry *e = find(object_name);
    return e ? e->key : NULL;
}

ame_handle ame_prefab_spawn(const char *object_name, const char *instance_name,
                           const float pos[3], float angle)
{
    const ame_prefab_entry *e = find(object_name);
    if (!e) {
        /* No kind matched the object name: a typo in a DCC marker name, or
         * a kind the game forgot to register. That is an AUTHORING error
         * and it has to name the offending string - "my level is missing
         * objects" is not a diagnosis. */
        ame_set_errorf(AME_ERR_NOT_FOUND,
                       "prefab: no kind matches object name '%s'",
                       object_name ? object_name : "(null)");
        return AME_HANDLE_INVALID;
    }
    /* The builder owns WHY it rejected (pool full, unknown sub-kind,
     * malformed id), and only the builder knows. So its diagnostic wins:
     * remember what was in the slot and fill it ourselves ONLY when the
     * builder left it exactly as it found it. A silent builder still gets
     * a diagnostic naming the key and the instance - "the builder said no"
     * is better than silence, and it is strictly better than a stale
     * error from an unrelated earlier failure.
     *
     * find() stays silent: ame_prefab_match() is a QUERY and its NULL is a
     * legitimate answer, so the diagnostic belongs to spawn() only. */
    const ame_error_code before = ame_last_error_code();
    ame_handle h = e->fn(e->user, instance_name ? instance_name : object_name,
                          pos, angle);
    if (!ame_handle_valid(h) && ame_last_error_code() == before)
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "prefab: builder for '%s' rejected '%s'",
                       e->key, instance_name ? instance_name : object_name);
    return h;
}

/* Marker-name grammar (levels.txt MARKERS v1, issue #221). The rules and
 * WHY each exists are documented on the declarations in prefab.h; the
 * messages here follow errors.txt: every refusal NAMES the object and
 * the rule it broke. */
int ame_prefab_validate_name(const char *name)
{
    if (!name || !name[0]) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "marker name: empty (v1 identity is kind letter + "
                      "stable id, e.g. 'E_slime_01')");
        return -1;
    }
    size_t n = strlen(name);
    if (n >= AME_MESH_NAME_MAX) {
        /* Blender caps ID names at 63 BYTES; a longer name cannot round
         * trip through the DCC and would silently merge or clip there.
         * Fail here, with the name in the message, instead. */
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "marker name '%s': %zu bytes, the cap is %d "
                       "(Blender ID names are 63 bytes; a name is not a "
                       "place for data)",
                       name, n, AME_MESH_NAME_MAX - 1);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
              || (c >= '0' && c <= '9'))) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "marker name '%s': illegal character '%c' "
                           "(names are identifiers: letters, digits, "
                           "underscore - no labels like '[Loop]' or "
                           "'TriggerDialogue:intro')",
                           name, c);
            return -1;
        }
    }
    /* Shape "K_rest...": ONE uppercase kind letter, then underscore-
     * separated non-empty segments. A multi-hump first segment
     * ("BoxCollider_floor") is a label; a kind word with a number glued
     * on ("Fuel120", "Mine3") is data the jam used to parse back OUT of
     * names - both die here. */
    if (!(name[0] >= 'A' && name[0] <= 'Z') || name[1] != '_') {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "marker name '%s': must be <kind letter>_<id> "
                       "(one uppercase kind letter, then stable id - "
                       "e.g. 'E_slime_01'); data-shaped names like "
                       "'Fuel120' are banned",
                       name);
        return -1;
    }
    if (name[n - 1] == '_' || strstr(name, "__") != NULL) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "marker name '%s': empty segment (segments are "
                       "separated by '_', none may be empty)",
                       name);
        return -1;
    }
    return 0;
}

int ame_prefab_validate_names(const char *const *names, int count)
{
    if (!names || count < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "marker names: NULL list or negative count");
        return -1;
    }
    for (int i = 0; i < count; i++) {
        if (ame_prefab_validate_name(names[i]) != 0)
            return -1; /* its own diagnostic already names the object */
        for (int j = 0; j < i; j++) {
            if (names[j] && strcmp(names[j], names[i]) == 0) {
                /* The full name IS the marker identity (levels.txt
                 * MARKERS). A repeated name - a duplicated stable id -
                 * is an authoring bug, not last-one-wins: the second
                 * marker would silently shadow or merge with the
                 * first. */
                ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                               "marker name '%s': duplicate (positions "
                               "%d and %d; the full name is the marker "
                               "identity - a repeated stable id is an "
                               "authoring bug, not last-one-wins)",
                               names[i], j, i);
                return -1;
            }
        }
    }
    return 0;
}
