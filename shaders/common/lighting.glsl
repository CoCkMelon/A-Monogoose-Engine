/* ame-next shader module: forward-lighting equation for lit vertex
 * shaders. dir = the direction the light TRAVELS. range <= 0 disables
 * the point light. ndl is returned for the shadow bias + diffuse terms. */
vec3 ame_forward_light(vec3 nrm, vec3 pos,
                       vec3 ldir, vec3 lcol, vec3 lamb,
                       vec3 ppos, vec3 pcol, float prange,
                       out float ndl) {
    vec3 n = normalize(nrm);
    ndl = max(dot(n, -ldir), 0.0);
    vec3 light = lamb + lcol * ndl;
    if (prange > 0.0) {
        vec3 d3 = ppos - pos;
        float d3_len2 = dot(d3, d3);
        float att = max(0.0, 1.0 - sqrt(d3_len2) / prange);
        /* A light AT the fragment gives d3 == 0, and normalize(vec3(0))
         * is 0 * inversesqrt(0) = NaN - which then poisons the whole
         * light colour (a NaN in a lit surface goes black or garbage).
         * Guard on the squared length, so the direction is only
         * normalised when there IS one; with no direction there is no
         * diffuse term either. */
        if (d3_len2 > 1e-12) {
            vec3 d3n = d3 * inversesqrt(d3_len2);
            light += pcol * (max(dot(n, d3n), 0.0) * att * att);
        }
    }
    return light;
}
