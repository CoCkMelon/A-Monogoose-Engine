/* Test-only access to the real web backend's ring. This translation unit
 * replaces (not supplements) audio_backend_web.c in the probe build. */
#include "../src/audio_backend_web.c"

int stall_probe_capacity_frames(void) {
    return g_web_be && g_web_be->channels
        ? (int)(g_web_be->cap_samples / (uint32_t)g_web_be->channels) : 0;
}
int stall_probe_fill_frames(void) {
    if (!g_web_be || !g_web_be->channels) return 0;
    uint32_t h = atomic_load_explicit(&g_web_be->head, memory_order_acquire);
    uint32_t t = atomic_load_explicit(&g_web_be->tail, memory_order_acquire);
    return (int)((t - h) / (uint32_t)g_web_be->channels);
}
