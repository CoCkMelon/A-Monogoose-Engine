/* ame-next shader module: the sRGB transfer functions (docs/color.txt).
 *
 * EXACT piecewise sRGB (IEC 61966-2-1), not a gamma-2.2 approximation:
 * the approximation is visibly wrong in the darks (at 10% gray the two
 * differ by ~7/255) and the exact curve costs three more instructions.
 * "Naive" in docs/color.txt names the COVERAGE of the pipeline (fixed
 * conversion points, LDR only, no tone mapping), never a sloppy curve.
 *
 * ALPHA IS NEVER RUN THROUGH THESE. Alpha is linear coverage by
 * convention on every path; decoding it would change every blend.
 */
vec3 ame_srgb_to_lin(vec3 c) {
    c = max(c, vec3(0.0)); /* #248 item 4: pow() is undefined on negatives;
                            * clamp first so no shader can poison the mix */
    vec3 lo = c / 12.92;
    vec3 hi = pow((c + vec3(0.055)) / vec3(1.055), vec3(2.4));
    return mix(hi, lo, lessThanEqual(c, vec3(0.04045)));
}

vec3 ame_lin_to_srgb(vec3 c) {
    c = max(c, vec3(0.0)); /* #248 item 4: same - pow(negative, 1/2.4) */
    vec3 lo = c * 12.92;
    vec3 hi = vec3(1.055) * pow(c, vec3(1.0 / 2.4)) - vec3(0.055);
    return mix(hi, lo, lessThanEqual(c, vec3(0.0031308)));
}
