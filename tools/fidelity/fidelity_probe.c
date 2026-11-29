/* fidelity_probe.c — S5 (MEASURE, issue #4) WP1a.
 *
 * THROWAWAY. Not part of the engine, not built by CMake, not committed as a
 * tool. Its only job is to print what Assimp reads out of fixture.glb so the
 * numbers can be compared against blender_truth.json, which was produced by a
 * different code path in the same run. If this file ever becomes load-bearing,
 * something has gone wrong - S6 is the baker and it is a different program.
 *
 * Usage: fidelity_probe <fixture.glb>
 * Prints JSON on stdout so the compare is a diff, not an eyeball.
 */
#include <assimp/version.h>
#include <assimp/cimport.h>
#include <assimp/postprocess.h>
#include <assimp/types.h>
#include <assimp/matrix4x4.h>
#include <assimp/scene.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

static void jstr(const char *s) {
    putchar('"');
    for (; s && *s; s++) {
        if (*s == '"' || *s == '\\') printf("\\%c", *s);
        else if ((unsigned char)*s < 0x20) printf("\\u%04x", *s);
        else putchar(*s);
    }
    putchar('"');
}

static void jnum(float v) {
    if (isnan(v)) printf("null");
    else if (fabsf(v) < 1e-7f) printf("0.0");
    else printf("%.6f", (double)v);
}

static void jmat(const struct aiMatrix4x4 *m) {
    /* column-major output to match the Blender side, which emits
     * matrix_local as row[0..3] then row[1]... let us be explicit: Blender's
     * matrix_local iterated as "for row in m for v in row" is ROW-major
     * serialization of a row-major matrix. aiMatrix4x4 is also row-major and
     * indexes a1..a4 = row 0. So iterate rows. */
    /* ai_real is double in this build (defs.h:257), so a float* walk reads
     * past the end of a 128-byte struct - ASan caught it as a
     * heap-buffer-overflow. Read through ai_real and cast at the boundary. */
    const ai_real *v = &m->a1;
    printf("[");
    for (int i = 0; i < 16; i++) {
        if (i) printf(", ");
        printf("%.6f", (double)v[i]);
    }
    printf("]");
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <fixture.glb>\n", argv[0]); return 2; }

    /* Deliberately the SAME post-process flags the S6 baker would use, and no
     * more: no aiProcess_GlobalScale, no aiProcess_PreTransformVertices (which
     * would flatten the hierarchy and destroy the thing being measured). */
    const struct aiScene *sc = aiImportFile(argv[1],
        aiProcess_Triangulate | aiProcess_SortByPType);

    if (!sc) {
        printf("{\"error\": "); jstr(aiGetErrorString()); printf("}\n");
        return 1;
    }

    printf("{\n");
    /* aiGetVersionString does not exist in the 5.x C API - only the numeric
     * accessors. Assembled by hand so the version is on the record with the
     * numbers it produced. */
    printf("  \"assimp_version\": \"%u.%u.%u\",\n",
           aiGetVersionMajor(), aiGetVersionMinor(), aiGetVersionRevision());
    /* node count is derived below; count it here with the same walk so the
     * number in the header cannot disagree with the list that follows */
    unsigned node_count = 0;
    {
        struct aiNode *stk[512]; int sp = 0;
        stk[sp++] = sc->mRootNode;
        while (sp > 0) {
            struct aiNode *nd = stk[--sp];
            node_count++;
            for (unsigned c = 0; c < nd->mNumChildren && sp < 512; c++)
                stk[sp++] = nd->mChildren[c];
        }
    }
    printf("  \"counts\": {\"meshes\": %u, \"nodes\": %u, \"animations\": %u, "
           "\"materials\": %u},\n",
           sc->mNumMeshes, node_count, sc->mNumAnimations, sc->mNumMaterials);

    /* --- bones: a node is a bone iff it is referenced by a mesh's bone list.
     * Assimp does NOT give bones an index in the scene graph; the baker has to
     * derive it, and the derivation order is exactly what can disagree with
     * Blender, so print the derivation rather than the result. */
    printf("  \"bones\": [");
    int first_bone = 1;
    for (unsigned mi = 0; mi < sc->mNumMeshes; mi++) {
        const struct aiMesh *m = sc->mMeshes[mi];
        for (unsigned bi = 0; bi < m->mNumBones; bi++) {
            const struct aiBone *b = m->mBones[bi];
            if (!first_bone) printf(",");
            first_bone = 0;
            printf("\n    {\"name\": "); jstr(b->mName.data);
            printf(", \"mesh\": "); jstr(m->mName.data);
            printf(", \"bone_order_in_mesh\": %u", bi);
            printf(", \"num_weights\": %u", b->mNumWeights);
            printf(", \"offset_matrix\": "); jmat(&b->mOffsetMatrix);
            printf("}");
        }
    }
    printf("\n  ],\n");

    /* --- node table: name + parent, so the hierarchy can be rebuilt and
     * compared. Blender calls these objects; glTF calls them nodes; Assimp
     * gives one tree with the armature root in it. */
    printf("  \"nodes\": [");
    /* flatten with an explicit stack: Assimp's node tree has no parent links */
    {
        const int MAXD = 64, MAXN = 4096;
        struct aiNode *stk[MAXD]; int sp = 0;
        struct aiNode *par[MAXN]; int n = 0;
        stk[sp++] = sc->mRootNode;
        while (sp > 0 && n < MAXN) {
            struct aiNode *nd = stk[--sp];
            par[n++] = nd;   /* parent looked up later by containment */
            for (unsigned c = 0; c < nd->mNumChildren; c++)
                if (sp < MAXD) stk[sp++] = nd->mChildren[c];
        }
        for (int i = 0; i < n; i++) {
            const char *pname = NULL;
            for (int j = 0; j < n && !pname; j++) {
                if (j == i) continue;
                for (unsigned c = 0; c < par[j]->mNumChildren; c++)
                    if (par[j]->mChildren[c] == par[i]) { pname = par[j]->mName.data; break; }
            }
            if (i) printf(",");
            printf("\n    {\"name\": "); jstr(par[i]->mName.data);
            printf(", \"parent\": "); if (pname) jstr(pname); else printf("null");
            printf(", \"meshes\": %u, \"matrix\": ", par[i]->mNumMeshes);
            jmat(&par[i]->mTransformation);
            printf("}");
        }
    }
    printf("\n  ],\n");

    /* --- per-vertex joint/weight counts: the measurement that decides whether
     * the baked parallel-array layout (S6: joints/weights as parallel const
     * arrays with ame_mesh_vert staying float[8]) can represent this file at
     * all, and whether weights survive un-normalized. */
    printf("  \"mesh\": [");
    for (unsigned mi = 0; mi < sc->mNumMeshes; mi++) {
        const struct aiMesh *m = sc->mMeshes[mi];
        if (mi) printf(",");
        printf("\n    {\"name\": "); jstr(m->mName.data);
        printf(", \"verts\": %u, \"faces\": %u, \"has_bones\": %s",
               m->mNumVertices, m->mNumFaces, m->mNumBones ? "true" : "false");
        printf(", \"vert_influences\": [");
        for (unsigned v = 0; v < m->mNumVertices; v++) {
            /* Assimp stores weights per BONE, not per vertex, so the per-vertex
             * count is a derived quantity - count, then report. */
            int cnt = 0; float sum = 0.0f;
            for (unsigned bi = 0; bi < m->mNumBones; bi++) {
                const struct aiBone *b = m->mBones[bi];
                for (unsigned w = 0; w < b->mNumWeights; w++)
                    if (b->mWeights[w].mVertexId == v) { cnt++; sum += b->mWeights[w].mWeight; }
            }
            if (v) printf(",");
            printf("{\"v\": %u, \"influences\": %d, \"sum\": %.6f}", v, cnt, (double)sum);
        }
        printf("]}");
    }
    printf("\n  ],\n");

    printf("  \"clips\": [");
    for (unsigned ai = 0; ai < sc->mNumAnimations; ai++) {
        const struct aiAnimation *a = sc->mAnimations[ai];
        if (ai) printf(",");
        printf("\n    {\"name\": "); jstr(a->mName.data);
        printf(", \"channels\": %u", a->mNumChannels);
        printf(", \"duration\": %.6f", (double)a->mDuration);
        printf(", \"ticks_per_second\": %.6f", (double)a->mTicksPerSecond);
        printf(", \"channel_detail\": [");
        for (unsigned ci = 0; ci < a->mNumChannels; ci++) {
            const struct aiNodeAnim *ch = a->mChannels[ci];
            /* glTF stores rotation as QUATERNION keys; Assimp maps them to
             * mRotationKeys. Report every key kind so an exporter that moved
             * the data cannot hide. */
            if (ci) printf(",");
            printf("\n      {\"node\": "); jstr(ch->mNodeName.data);
            printf(", \"pos_keys\": %u, \"rot_keys\": %u, \"scale_keys\": %u",
                   ch->mNumPositionKeys, ch->mNumRotationKeys, ch->mNumScalingKeys);
            printf(", \"first_times\": [");
            int any = 0;
            for (unsigned k = 0; k < ch->mNumPositionKeys && k < 2; k++) {
                if (any++) printf(","); printf("%.6f", (double)ch->mPositionKeys[k].mTime);
            }
            for (unsigned k = 0; k < ch->mNumRotationKeys && k < 2; k++) {
                if (any++) printf(","); printf("%.6f", (double)ch->mRotationKeys[k].mTime);
            }
            /* Interpolation is NOT a channel property in Assimp 5.x: it lives
             * on each KEY (aiQuatKey::mInterpolation). So the honest report is
             * the SET of modes across the keys, plus whether they agree. A
             * baker that reads one mode per channel is reading a field that
             * does not exist; one that assumes LINEAR is assuming something
             * nobody asserted. */
            printf("], \"key_interpolation\": [");
            {
                const char *seen[4]; int ns = 0;
                for (unsigned k = 0; k < ch->mNumRotationKeys; k++) {
                    const char *m = "unknown";
                    switch (ch->mRotationKeys[k].mInterpolation) {
                    case aiAnimInterpolation_Step: m = "STEP"; break;
                    case aiAnimInterpolation_Linear: m = "LINEAR"; break;
                    case aiAnimInterpolation_Spherical_Linear: m = "SPHERICAL_LINEAR"; break;
                    case aiAnimInterpolation_Cubic_Spline: m = "CUBICSPLINE"; break;
                    default: break;
                    }
                    int dup = 0;
                    for (int i = 0; i < ns; i++) if (seen[i] == m) dup = 1;
                    if (!dup && ns < 4) seen[ns++] = m;
                }
                for (int i = 0; i < ns; i++) { if (i) printf(", "); jstr(seen[i]); }
            }
            printf("], \"key_interp_uniform\": %s",
                   ch->mNumRotationKeys > 0 &&
                   ch->mRotationKeys[0].mInterpolation ==
                     ch->mRotationKeys[ch->mNumRotationKeys-1].mInterpolation
                   ? "true" : "false");
            printf("}");
        }
        printf("\n    ]}");
    }
    printf("\n  ]\n}\n");

    aiReleaseImport(sc);
    return 0;
}
