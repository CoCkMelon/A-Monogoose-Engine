/* ame-next - the capture-mode shot flow, shared by EVERY bootstrap.
 *
 * Stage 0's exit-for-capture is not a desktop feature: the web gates
 * capture real browser pixels through the SAME flow (W3c.2c's parity
 * gate compares GL and WebGPU frames byte for byte), so the flow lives
 * here and both bootstraps call it once per frame after their render:
 *
 *   capture_shot_init()        once at bring-up (reads the env recipe);
 *   capture_shot_if_due(w, h)  once per frame; true = the shot is done
 *                              (written or failed by name) and the app's
 *                              job is over - the caller exits.
 *
 * THE CAPTURE IS TWO-PHASE where the backend's readback is (the WebGPU
 * map lands on a later frame): the due frame REQUESTS, later frames
 * POLL THE SAME BUFFERS until rp_read_pixels answers true, and only
 * then does the PPM write happen and the app's job end. A one-frame-
 * late read is wrong for goldens (scenes animate; frame K-1 is not
 * frame K), so the request is pinned to its frame and the loop simply
 * lives one frame longer (the e81b62d review's demand: no capture
 * parity claim without real pixels - these are the real pixels).
 */
#ifndef AME_INTERNAL_CAPTURE_SHOT_H
#define AME_INTERNAL_CAPTURE_SHOT_H

#include <stdbool.h>

/* Read AME_SHOT_PPM / AME_SHOT_FRAMES / AME_SHOT_NOFLIP once at
 * bring-up (docs/env.txt is the contract; an override that is not
 * logged is hidden state). No-op without AME_SHOT_PPM. */
void capture_shot_init(void);

/* True when the shot is FINISHED (the PPM was written, or the capture
 * failed by name) - the caller exits, capture done. False means keep
 * the frames coming: not due yet, or the WebGPU map is still in flight
 * (AME_ERR_ASYNC_PENDING on the last call; the wait is bounded at 240
 * frames so a stuck map can never wedge the app). */
bool capture_shot_if_due(int w, int h);

#endif /* AME_INTERNAL_CAPTURE_SHOT_H */
