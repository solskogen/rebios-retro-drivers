/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_pre_setup.inc - Shared triangle pre-setup implementation for
 * i586 (igfxgl_rast.c) and SSE2 (igfxgl_sse2.c, zero fnstsw/fistpl/x87).
 *
 * Caller must define:
 *   GL_PRE_FN_NAME  (function identifier)
 *   GL_PRE_FTOI(x)  (float -> int32_t round-to-nearest-even)
 *   GL_PRE_FLOORI(x)(float -> int32_t floor)
 *   Optionally define GL_PRE_DEFINE_HELPERS when included outside igfxgl_rast.c.
 */
#ifdef GL_PRE_DEFINE_HELPERS
static __inline uint32_t gl_f2u(float x) {
    union { float f; uint32_t u; } v;
    v.f = x;
    return v.u;
}
static __inline int gl_fabs_lt_u(float x, uint32_t maxBits) {
    return (gl_f2u(x) & 0x7FFFFFFFu) < maxBits;
}
static __inline int gl_fast_blend_mode(const IGFXGL_PRIM_STATE *st) {
    if (!(st->flags & IGFXGL_PF_BLEND)) return 0;
    if (st->blendSrc == IGFXGL_SRC_ALPHA && st->blendDst == IGFXGL_ONE_MINUS_SRC_ALPHA) return 1;
    if (st->blendSrc == IGFXGL_SRC_ALPHA && st->blendDst == IGFXGL_ONE) return 2;
    if (st->blendSrc == IGFXGL_ONE && st->blendDst == IGFXGL_ONE) return 3;
    if (st->blendSrc == IGFXGL_ONE && st->blendDst == IGFXGL_ONE_MINUS_SRC_ALPHA) return 4;
    if ((st->blendSrc == IGFXGL_DST_COLOR && st->blendDst == IGFXGL_ZERO) ||
        (st->blendSrc == IGFXGL_ZERO && st->blendDst == IGFXGL_SRC_COLOR)) return 5;
    if (st->blendSrc == IGFXGL_ONE && st->blendDst == IGFXGL_ZERO) return 6;
    if (st->blendSrc == IGFXGL_ONE && st->blendDst == IGFXGL_SRC_ALPHA) return 7;
    return 8;
}
static __inline uint32_t gl_mip_level_from_rho(float rho, uint32_t maxLevel) {
    union { float f; uint32_t u; } v;
    uint32_t li;
    if (rho <= 1.41421356f) return 0u;
    v.f = rho;
    li = (v.u - 0x3F3504F3u) >> 23;
    return (li > maxLevel) ? maxLevel : li;
}
static __inline void gl_mmx_fill_comb(
    int isReplace, uint32_t isFlat, uint8_t triFogMode, uint32_t fConst,
    uint32_t fR, uint32_t fG, uint32_t fB, uint32_t fA,
    uint32_t fogRB, uint32_t fogG,
    uint16_t outMul[4], uint16_t outAdd[4])
{
    uint32_t wF = (triFogMode == 1u) ? (fConst + (fConst >> 7)) : 256u;
    uint32_t wI = 256u - wF;
    uint32_t addB = (fogRB & 0xFFu) * wI + 128u;
    uint32_t addG = fogG * wI + 128u;
    uint32_t addR = ((fogRB >> 16) & 0xFFu) * wI + 128u;
    if (!isReplace && isFlat) {
        uint32_t wB = fB + (fB >> 7);
        uint32_t wG = fG + (fG >> 7);
        uint32_t wR = fR + (fR >> 7);
        uint32_t wA = fA + (fA >> 7);
        outMul[0] = (uint16_t)((wB * wF + 128u) >> 8);
        outMul[1] = (uint16_t)((wG * wF + 128u) >> 8);
        outMul[2] = (uint16_t)((wR * wF + 128u) >> 8);
        outMul[3] = (uint16_t)wA;
    } else {
        outMul[0] = (uint16_t)wF;
        outMul[1] = (uint16_t)wF;
        outMul[2] = (uint16_t)wF;
        outMul[3] = 256u;
    }
    outAdd[0] = (uint16_t)addB;
    outAdd[1] = (uint16_t)addG;
    outAdd[2] = (uint16_t)addR;
    outAdd[3] = 128u;
}
static __inline uint8_t gl_mmx_eff_blend(
    int blendMode, const IGFXGL_TEX_OBJ *tex0,
    uint8_t colMode, int isReplace, uint32_t isFlat,
    uint32_t fA, uint32_t vc0, uint32_t vc1, uint32_t vc2,
    uint8_t *outConstAlpha)
{
    *outConstAlpha = 0u;
    if (blendMode == 7 && tex0->isOpaqueAlpha) {
        int unifA = (colMode <= 1u) ||
                    (((vc0 >> 24) == (vc1 >> 24)) && ((vc0 >> 24) == (vc2 >> 24)));
        if (unifA) {
            uint32_t ca = isReplace ? 255u : (isFlat ? fA : (vc0 >> 24));
            if (ca == 0u) return 0u;
            if (ca == 255u) return 8u;
            *outConstAlpha = (uint8_t)ca;
            return 9u;
        }
    }
    return (uint8_t)blendMode;
}
#endif

static __inline uint32_t gl_pre_apply_fog_bgra(uint32_t c, uint32_t fogRgb, float fogF) {
    uint32_t fgi = (uint32_t)gl_clampi(GL_PRE_FTOI(fogF * 255.0f), 0, 255);
    uint32_t inv = 255u - fgi;
    uint32_t rb = (((c & 0x00FF00FFu) * fgi + (fogRgb & 0x00FF00FFu) * inv + 0x00800080u) >> 8) & 0x00FF00FFu;
    uint32_t gg = ((((c >> 8) & 0xFFu) * fgi + ((fogRgb >> 8) & 0xFFu) * inv + 128u) >> 8) & 0xFFu;
    return (c & 0xFF000000u) | rb | (gg << 8);
}

void GL_PRE_FN_NAME(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    uint32_t         start,
    uint32_t         count)
{
    uint32_t i, end;
    int32_t clipL, clipT, clipR, clipB;
    uint32_t lastStIdx = 0xFFFFFFFFu;
    int stMode = 0, stBlendMode = 0, stCanAuto = 0, stFilterDiff = 0;
    uint32_t stFlags = 0u, stEnvMode = 0u, stHasFog = 0u, stFogRB = 0u, stFogG = 0u, stFogCol32 = 0u;
    uint32_t stIsFlagFlat = 0u, stHasOffset = 0u, stIsLess = 1u;
    const IGFXGL_TEX_OBJ *stTex0 = NULL;
    float stFwL0 = 0.0f, stFhL0 = 0.0f, stPolyOffF = 0.0f, stPolyOffU = 0.0f;

    if (!p || !fb || !p->preTris || !p->prims || !p->states || !fb->depth || !fb->color) {
        return;
    }
    clipL = fb->clipL; clipT = fb->clipT; clipR = fb->clipR; clipB = fb->clipB;
    end = start + count;
    if (end > p->primCount) end = p->primCount;

    for (i = start; i < end; i++) {
        IGFXGL_PRE_TRI *pre = &p->preTris[i];
        const IGFXGL_PRIM *pr = &p->prims[i];
        const IGFXGL_SCR_VERT *v0, *v1, *v2;
        const IGFXGL_TEX_LEVEL *lv0;
        uint32_t stIdx, vc0, vc1, vc2, vcFlat, flatPx, fR, fG, fB, fA, fConst = 255u, autoLvl;
        uint32_t triHasFog, triPxCheck;
        uint8_t triFogMode = 0u, mmxBlendMode, mmxConstAlpha = 0u;
        int isReplace, linear0 = 0, lvlOk = 0;
        int triMinX, triMaxX, triMinY, triMaxY, hMinY, hMaxY;
        float denom, invDenom;
        float a0, b0, a1, b1, a2, b2, invA0, invA1, invA2;
        int tl0, tl1, tl2;
        int32_t lx0 = 0, ldx0 = 0, rx0 = 0, rdx0 = 0, ex1 = 0, edx1 = 0, nL = 0, nR = 0;
        float ddx_z, ddy_z, zBias = 0.0f, ddx_s_aff = 0.0f, ddy_s_aff = 0.0f, ddx_t_aff = 0.0f, ddy_t_aff = 0.0f;
        float ddx_f = 0.0f, ddy_f = 0.0f;
        float dxA, dyA, z0b, z1b, z2b, zTriMin, fw0, fh0, ddx_u, ddy_u, ddx_v, ddy_v, uA, vA;
        int32_t triW, triH, z6Anchor, dz6Dx, dz6Dy, fg16Anchor = 0, dfg16Dx = 0, dfg16Dy = 0;
        uint32_t u16Anchor, du16Dx, du16Dy, v16Anchor, dv16Dx, dv16Dy;
        int32_t dyH;
        int zNonNeg = 0;
        uint8_t preFlags = 0u;

        pre->flags = 0u;
        if (pr->kind != IGFXGL_PRIM_TRI) continue;

        stIdx = pr->stateIdx;
        if (stIdx != lastStIdx) {
            const IGFXGL_PRIM_STATE *st = &p->states[stIdx];
            uint32_t flags = st->flags;
            uint32_t texMask = flags & (IGFXGL_PF_TEX0 | IGFXGL_PF_TEX1);
            lastStIdx = stIdx;
            stMode = 0;
            if (!((flags & (IGFXGL_PF_ALPHA_TEST | IGFXGL_PF_STENCIL_TEST)) ||
                  !(flags & IGFXGL_PF_COLOR_MASK_ALL)) &&
                (flags & IGFXGL_PF_DEPTH_TEST) && (flags & IGFXGL_PF_DEPTH_WRITE)) {
                if (fb->useMmx && texMask == IGFXGL_PF_TEX0 && st->tex[0] &&
                    st->depthFunc == IGFXGL_LESS) {
                    int bm = gl_fast_blend_mode(st);
                    const IGFXGL_TEX_OBJ *tx = st->tex[0];
                    uint32_t env = st->texEnvMode[0];
                    if ((bm == 0 || bm == 6 || bm == 7) &&
                        tx->wrapS == IGFXGL_REPEAT && tx->wrapT == IGFXGL_REPEAT &&
                        (env == IGFXGL_REPLACE || env == IGFXGL_MODULATE)) {
                        int needMip = (tx->maxLevel > 0u &&
                                       (tx->minFilter == IGFXGL_NEAREST_MIPMAP_NEAREST ||
                                        tx->minFilter == IGFXGL_LINEAR_MIPMAP_NEAREST ||
                                        tx->minFilter == IGFXGL_NEAREST_MIPMAP_LINEAR ||
                                        tx->minFilter == IGFXGL_LINEAR_MIPMAP_LINEAR));
                        int fDiff = (tx->minFilter != tx->magFilter);
                        int cAuto = (tx->maxLevel == 0u && tx->autoMipMax > 0u);
                        if (!needMip && (!fDiff || cAuto)) {
                            stMode = 1;
                            stFlags = flags;
                            stIsFlagFlat = flags & IGFXGL_PF_FLAT;
                            stHasFog = flags & IGFXGL_PF_FOG;
                            stHasOffset = flags & IGFXGL_PF_OFFSET_FILL;
                            stIsLess = 1u;
                            stBlendMode = bm;
                            stEnvMode = env;
                            stTex0 = tx;
                            stCanAuto = cAuto;
                            stFilterDiff = fDiff;
                            stFwL0 = (float)tx->levels[0].width;
                            stFhL0 = (float)tx->levels[0].height;
                            stFogRB = st->fogColor & 0x00FF00FFu;
                            stFogG  = (st->fogColor >> 8) & 0xFFu;
                            stFogCol32 = (stFogRB | (stFogG << 8)) & 0x00FFFFFFu;
                            stPolyOffF = st->polyOffsetFactor;
                            stPolyOffU = st->polyOffsetUnits;
                        }
                    }
                } else if (texMask == 0u && !(flags & IGFXGL_PF_BLEND) &&
                           (st->depthFunc == IGFXGL_LESS || st->depthFunc == IGFXGL_LEQUAL)) {
                    stMode = 2;
                    stFlags = flags;
                    stIsFlagFlat = flags & IGFXGL_PF_FLAT;
                    stHasFog = flags & IGFXGL_PF_FOG;
                    stHasOffset = flags & IGFXGL_PF_OFFSET_FILL;
                    stIsLess = (st->depthFunc == IGFXGL_LESS) ? 1u : 0u;
                    stFogRB = st->fogColor & 0x00FF00FFu;
                    stFogG  = (st->fogColor >> 8) & 0xFFu;
                    stFogCol32 = (stFogRB | (stFogG << 8)) & 0x00FFFFFFu;
                    stPolyOffF = st->polyOffsetFactor;
                    stPolyOffU = st->polyOffsetUnits;
                }
            }
        }
        if (stMode == 0) continue;

        v0 = &pr->v[0]; v1 = &pr->v[1]; v2 = &pr->v[2];
        vc0 = v0->color; vc1 = v1->color; vc2 = v2->color; vcFlat = vc2;
        if (stMode == 1 && !stIsFlagFlat && !(vc0 == vc1 && vc0 == vc2)) continue;

        triMinX = GL_PRE_FLOORI(gl_minf(v0->sx, gl_minf(v1->sx, v2->sx)));
        triMaxX = GL_PRE_FLOORI(gl_maxf(v0->sx, gl_maxf(v1->sx, v2->sx))) + 1;
        triMinY = GL_PRE_FLOORI(gl_minf(v0->sy, gl_minf(v1->sy, v2->sy)));
        triMaxY = GL_PRE_FLOORI(gl_maxf(v0->sy, gl_maxf(v1->sy, v2->sy))) + 1;
        if (triMaxX <= clipL || triMinX >= clipR || triMaxY <= clipT || triMinY >= clipB) {
            pre->flags = IGFXGL_PREF_CULLED;
            if (p->primBounds) p->primBounds[i] = 0u;
            continue;
        }
        if (triMinX < -4096 || triMaxX > 8192 || triMinY < -4096 || triMaxY > 8192) {
            continue;
        }

        denom = (v1->sx - v0->sx) * (v2->sy - v0->sy) - (v2->sx - v0->sx) * (v1->sy - v0->sy);
        if ((gl_f2u(denom) & 0x7FFFFFFFu) < 0x358637BDu) {
            pre->flags = IGFXGL_PREF_CULLED;
            if (p->primBounds) p->primBounds[i] = 0u;
            continue;
        }
        if ((gl_f2u(denom) & 0x80000000u) != 0u) {
            const IGFXGL_SCR_VERT *tmp = v1; v1 = v2; v2 = tmp;
            { uint32_t tcol = vc1; vc1 = vc2; vc2 = tcol; }
            denom = -denom;
        }

        a0 = v0->sy - v1->sy; b0 = v1->sx - v0->sx;
        a1 = v1->sy - v2->sy; b1 = v2->sx - v1->sx;
        a2 = v2->sy - v0->sy; b2 = v0->sx - v2->sx;
        {
            int32_t ba0 = (int32_t)gl_f2u(a0);
            int32_t ba1 = (int32_t)gl_f2u(a1);
            int32_t ba2 = (int32_t)gl_f2u(a2);
            uint32_t ua0 = (uint32_t)ba0 & 0x7FFFFFFFu;
            uint32_t ua1 = (uint32_t)ba1 & 0x7FFFFFFFu;
            uint32_t ua2 = (uint32_t)ba2 & 0x7FFFFFFFu;
            tl0 = (ba0 > 0) || (ua0 == 0u && (int32_t)gl_f2u(b0) > 0);
            tl1 = (ba1 > 0) || (ua1 == 0u && (int32_t)gl_f2u(b1) > 0);
            tl2 = (ba2 > 0) || (ua2 == 0u && (int32_t)gl_f2u(b2) > 0);
            hMinY = triMinY;
            hMaxY = triMaxY;
            dyH = 0;

            if (ua0 != 0u && ua1 != 0u && ua2 != 0u) {
                float s0, s1, s2, xAt0, xAt1, xAt2;
                int32_t d0, d1, d2, x0, x1, x2, bx;
                if (ua0 <= 0x358637BDu || ua1 <= 0x358637BDu || ua2 <= 0x358637BDu) continue;
#ifdef GL_PRE_USE_SSE2_RCP
                {
                    __m128 iv = sse2_rcp_nr2_ps(_mm_setr_ps(denom, a0, a1, a2));
                    __m128 sVec = _mm_mul_ps(_mm_setr_ps(0.0f, -b0, -b1, -b2), iv);
                    __m128 sxVec = _mm_sub_ps(_mm_setr_ps(0.0f, v0->sx, v1->sx, v2->sx), _mm_set1_ps(0.5f));
                    __m128 dyVec = _mm_sub_ps(_mm_set1_ps((float)triMinY + 0.5f),
                                              _mm_setr_ps(0.0f, v0->sy, v1->sy, v2->sy));
                    __m128 xVec = _mm_add_ps(sxVec, _mm_mul_ps(sVec, dyVec));
                    __m128 absM = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
                    __m128 sOk = _mm_cmplt_ps(_mm_and_ps(sVec, absM),
                                              _mm_castsi128_ps(_mm_set1_epi32(0x46000000)));
                    __m128 xOk = _mm_cmplt_ps(_mm_and_ps(xVec, absM),
                                              _mm_castsi128_ps(_mm_set1_epi32(0x467A0000)));
                    __m128 sc16 = _mm_set1_ps(65536.0f);
                    __m128i dVecI, xVecI;
                    (void)invA0; (void)invA1; (void)invA2;
                    (void)s0; (void)s1; (void)s2; (void)xAt0; (void)xAt1; (void)xAt2;
                    if ((_mm_movemask_ps(_mm_and_ps(sOk, xOk)) & 0xE) != 0xE) {
                        continue;
                    }
                    invDenom = _mm_cvtss_f32(iv);
                    dVecI = _mm_cvtps_epi32(_mm_mul_ps(sVec, sc16));
                    xVecI = _mm_cvtps_epi32(_mm_mul_ps(xVec, sc16));
                    d0 = _mm_cvtsi128_si32(_mm_shuffle_epi32(dVecI, 0x55));
                    d1 = _mm_cvtsi128_si32(_mm_shuffle_epi32(dVecI, 0xAA));
                    d2 = _mm_cvtsi128_si32(_mm_shuffle_epi32(dVecI, 0xFF));
                    x0 = _mm_cvtsi128_si32(_mm_shuffle_epi32(xVecI, 0x55));
                    x1 = _mm_cvtsi128_si32(_mm_shuffle_epi32(xVecI, 0xAA));
                    x2 = _mm_cvtsi128_si32(_mm_shuffle_epi32(xVecI, 0xFF));
                }
#else
                if ((gl_f2u(denom) - 0x38D1B717u) < (0x4B189680u - 0x38D1B717u) &&
                    (ua0 - 0x38D1B717u) < (0x461C4000u - 0x38D1B717u) &&
                    (ua1 - 0x38D1B717u) < (0x461C4000u - 0x38D1B717u) &&
                    (ua2 - 0x38D1B717u) < (0x461C4000u - 0x38D1B717u)) {
                    float p01 = denom * a0;
                    float p23 = a1 * a2;
                    float invAll = 1.0f / (p01 * p23);
                    float ip01 = invAll * p23;
                    float ip23 = invAll * p01;
                    invDenom = ip01 * a0;
                    invA0    = ip01 * denom;
                    invA1    = ip23 * a2;
                    invA2    = ip23 * a1;
                } else {
                    invDenom = 1.0f / denom;
                    invA0 = 1.0f / a0;
                    invA1 = 1.0f / a1;
                    invA2 = 1.0f / a2;
                }
                s0 = -b0 * invA0; xAt0 = (v0->sx - 0.5f) + s0 * ((float)triMinY + 0.5f - v0->sy);
                s1 = -b1 * invA1; xAt1 = (v1->sx - 0.5f) + s1 * ((float)triMinY + 0.5f - v1->sy);
                s2 = -b2 * invA2; xAt2 = (v2->sx - 0.5f) + s2 * ((float)triMinY + 0.5f - v2->sy);
                if (!(gl_fabs_lt_u(s0, 0x46000000u) && gl_fabs_lt_u(xAt0, 0x467A0000u) &&
                      gl_fabs_lt_u(s1, 0x46000000u) && gl_fabs_lt_u(xAt1, 0x467A0000u) &&
                      gl_fabs_lt_u(s2, 0x46000000u) && gl_fabs_lt_u(xAt2, 0x467A0000u))) {
                    continue;
                }
                d0 = GL_PRE_FTOI(s0 * 65536.0f); x0 = GL_PRE_FTOI(xAt0 * 65536.0f);
                d1 = GL_PRE_FTOI(s1 * 65536.0f); x1 = GL_PRE_FTOI(xAt1 * 65536.0f);
                d2 = GL_PRE_FTOI(s2 * 65536.0f); x2 = GL_PRE_FTOI(xAt2 * 65536.0f);
#endif
                if (ba0 > 0) { bx = x0 + (tl0 ? 65535 : 65536); lx0 = bx; ldx0 = d0; nL = 1; }
                else         { bx = x0 + (tl0 ? 65536 : 65535); rx0 = bx; rdx0 = d0; nR = 1; }
                if (ba1 > 0) {
                    bx = x1 + (tl1 ? 65535 : 65536);
                    if (nL == 0) { lx0 = bx; ldx0 = d1; } else { ex1 = bx; edx1 = d1; }
                    nL++;
                } else {
                    bx = x1 + (tl1 ? 65536 : 65535);
                    if (nR == 0) { rx0 = bx; rdx0 = d1; } else { ex1 = bx; edx1 = d1; }
                    nR++;
                }
                if (ba2 > 0) {
                    bx = x2 + (tl2 ? 65535 : 65536);
                    if (nL == 0) { lx0 = bx; ldx0 = d2; } else { ex1 = bx; edx1 = d2; }
                    nL++;
                } else {
                    bx = x2 + (tl2 ? 65536 : 65535);
                    if (nR == 0) { rx0 = bx; rdx0 = d2; } else { ex1 = bx; edx1 = d2; }
                    nR++;
                }
                if (!((nL == 2 && nR == 1) || (nL == 1 && nR == 2))) continue;
            } else {
            /* Exactly 1 horizontal edge */
            int hCnt = (a0 == 0.0f) + (a1 == 0.0f) + (a2 == 0.0f);
            float hb, hvy, ea0, eb0, vx0, vy0, ea1, eb1, vx1, vy1, aa0, aa1;
            float s0, s1, xAt0, xAt1, ia0, ia1;
            int htl, t0, t1;
            int32_t d0, d1, x0, x1;
            if (hCnt != 1) continue;
            if (a0 == 0.0f) {
                hb = b0; hvy = v0->sy; htl = tl0;
                ea0 = a1; eb0 = b1; vx0 = v1->sx; vy0 = v1->sy; t0 = tl1;
                ea1 = a2; eb1 = b2; vx1 = v2->sx; vy1 = v2->sy; t1 = tl2;
            } else if (a1 == 0.0f) {
                hb = b1; hvy = v1->sy; htl = tl1;
                ea0 = a0; eb0 = b0; vx0 = v0->sx; vy0 = v0->sy; t0 = tl0;
                ea1 = a2; eb1 = b2; vx1 = v2->sx; vy1 = v2->sy; t1 = tl2;
            } else {
                hb = b2; hvy = v2->sy; htl = tl2;
                ea0 = a0; eb0 = b0; vx0 = v0->sx; vy0 = v0->sy; t0 = tl0;
                ea1 = a1; eb1 = b1; vx1 = v1->sx; vy1 = v1->sy; t1 = tl1;
            }
            uint32_t ua0 = gl_f2u(ea0) & 0x7FFFFFFFu;
            uint32_t ua1 = gl_f2u(ea1) & 0x7FFFFFFFu;
            (void)aa0; (void)aa1;
            if (hb == 0.0f || ua0 <= 0x358637BDu || ua1 <= 0x358637BDu) continue;
            if (hb > 0.0f) {
                int cand = GL_PRE_FLOORI(hvy - 0.5f);
                if (cand > hMinY) hMinY = cand;
                while (hMinY < hMaxY) {
                    float ev = hb * ((float)hMinY + 0.5f - hvy);
                    if (ev > 0.0f || (ev == 0.0f && htl)) break;
                    hMinY++;
                }
            } else {
                int cand = GL_PRE_FLOORI(hvy + 0.5f) + 1;
                if (cand < hMaxY) hMaxY = cand;
                while (hMaxY > hMinY) {
                    float ev = hb * ((float)(hMaxY - 1) + 0.5f - hvy);
                    if (ev > 0.0f || (ev == 0.0f && htl)) break;
                    hMaxY--;
                }
            }
            if (hMinY >= hMaxY || hMinY >= clipB || hMaxY <= clipT) {
                pre->flags = IGFXGL_PREF_CULLED;
                if (p->primBounds) p->primBounds[i] = 0u;
                continue;
            }
#ifdef GL_PRE_USE_SSE2_RCP
            {
                __m128 iv = sse2_rcp_nr2_ps(_mm_setr_ps(denom, ea0, ea1, 1.0f));
                invDenom = _mm_cvtss_f32(iv);
                ia0      = _mm_cvtss_f32(_mm_shuffle_ps(iv, iv, 0x55));
                ia1      = _mm_cvtss_f32(_mm_shuffle_ps(iv, iv, 0xAA));
            }
#else
            if ((gl_f2u(denom) - 0x38D1B717u) < (0x4B189680u - 0x38D1B717u) &&
                (ua0 - 0x38D1B717u) < (0x461C4000u - 0x38D1B717u) &&
                (ua1 - 0x38D1B717u) < (0x461C4000u - 0x38D1B717u)) {
                float p12 = ea0 * ea1;
                float invAll = 1.0f / (denom * p12);
                invDenom = invAll * p12;
                ia0 = invAll * (denom * ea1);
                ia1 = invAll * (denom * ea0);
            } else {
                invDenom = 1.0f / denom;
                ia0 = 1.0f / ea0;
                ia1 = 1.0f / ea1;
            }
#endif
            dyH = hMinY - triMinY;
            s0 = -eb0 * ia0; xAt0 = (vx0 - 0.5f) + s0 * ((float)triMinY + 0.5f - vy0);
            s1 = -eb1 * ia1; xAt1 = (vx1 - 0.5f) + s1 * ((float)triMinY + 0.5f - vy1);
            if (!(gl_fabs_lt_u(s0, 0x46000000u) && gl_fabs_lt_u(xAt0, 0x467A0000u) &&
                  gl_fabs_lt_u(s1, 0x46000000u) && gl_fabs_lt_u(xAt1, 0x467A0000u))) {
                continue;
            }
            {
                int64_t x0_64, x1_64;
                d0 = GL_PRE_FTOI(s0 * 65536.0f);
                d1 = GL_PRE_FTOI(s1 * 65536.0f);
                x0_64 = (int64_t)GL_PRE_FTOI(xAt0 * 65536.0f) + (int64_t)dyH * (int64_t)d0;
                x1_64 = (int64_t)GL_PRE_FTOI(xAt1 * 65536.0f) + (int64_t)dyH * (int64_t)d1;
                if (x0_64 < -0x40000000LL || x0_64 > 0x40000000LL ||
                    x1_64 < -0x40000000LL || x1_64 > 0x40000000LL) {
                    continue;
                }
                x0 = (int32_t)x0_64;
                x1 = (int32_t)x1_64;
            }
            if (ea0 > 0.0f && ea1 < 0.0f) {
                lx0 = x0 + (t0 ? 65535 : 65536); ldx0 = d0;
                rx0 = x1 + (t1 ? 65536 : 65535); rdx0 = d1;
            } else if (ea1 > 0.0f && ea0 < 0.0f) {
                lx0 = x1 + (t1 ? 65535 : 65536); ldx0 = d1;
                rx0 = x0 + (t0 ? 65536 : 65535); rdx0 = d0;
            } else {
                continue;
            }
            ex1 = lx0; edx1 = ldx0;
            nL = 2; nR = 1;
            }
        }

        /* Prevent signed 32-bit edge overflow in pre_tri_strip (dy * d, nm1 * d) */
        {
            int32_t hSpan = (hMaxY - hMinY) + 1;
            int32_t al = (ldx0 < 0) ? -ldx0 : ldx0;
            int32_t ar = (rdx0 < 0) ? -rdx0 : rdx0;
            int32_t ae = (edx1 < 0) ? -edx1 : edx1;
            int32_t mSlope = (al > ar) ? al : ar;
            if (ae > mSlope) mSlope = ae;
            if (hSpan > 0 && (int64_t)mSlope * (int64_t)hSpan > 0x60000000LL) {
                continue;
            }
            if (hSpan > 0 && (int64_t)mSlope * (int64_t)hSpan > 0x2F000000LL) {
                int64_t e0 = (int64_t)lx0 + (int64_t)hSpan * (int64_t)ldx0;
                int64_t e1 = (int64_t)rx0 + (int64_t)hSpan * (int64_t)rdx0;
                int64_t e2 = (int64_t)ex1 + (int64_t)hSpan * (int64_t)edx1;
                if (e0 < -0x70000000LL || e0 > 0x70000000LL ||
                    e1 < -0x70000000LL || e1 > 0x70000000LL ||
                    e2 < -0x70000000LL || e2 > 0x70000000LL) {
                    continue;
                }
            }
        }

        /* Zero-pixel quick check for tiny triangles (<= 4 rows) before gradients/mips */
        if ((hMaxY - hMinY) <= 4) {
            int32_t tlx = lx0, tex = ex1, trx = rx0, r;
            int32_t cMinX = (triMinX < clipL) ? clipL : triMinX;
            int32_t cMaxX = (triMaxX > clipR) ? clipR : triMaxX;
            triPxCheck = 0u;
            if (nL == 2) {
                for (r = hMinY; r < hMaxY; r++) {
                    int32_t xl = (tlx > tex) ? tlx : tex;
                    int32_t xs = xl >> 16, xe = trx >> 16;
                    if (xs < cMinX) xs = cMinX;
                    if (xe > cMaxX) xe = cMaxX;
                    if (xs < xe) { triPxCheck = 1u; break; }
                    tlx += ldx0; tex += edx1; trx += rdx0;
                }
            } else {
                for (r = hMinY; r < hMaxY; r++) {
                    int32_t xr = (trx < tex) ? trx : tex;
                    int32_t xs = tlx >> 16, xe = xr >> 16;
                    if (xs < cMinX) xs = cMinX;
                    if (xe > cMaxX) xe = cMaxX;
                    if (xs < xe) { triPxCheck = 1u; break; }
                    tlx += ldx0; trx += rdx0; tex += edx1;
                }
            }
            if (triPxCheck == 0u) {
                pre->flags = IGFXGL_PREF_CULLED;
                if (p->primBounds) p->primBounds[i] = 0u;
                continue;
            }
        }

        if (hMinY > triMinY || hMaxY < triMaxY) {
            int32_t bMin = (hMinY < clipT) ? clipT : hMinY;
            int32_t bMax = (hMaxY > clipB) ? clipB : hMaxY;
            if (bMin >= bMax) {
                pre->flags = IGFXGL_PREF_CULLED;
                if (p->primBounds) p->primBounds[i] = 0u;
                continue;
            }
            if (p->primBounds) {
                p->primBounds[i] = (uint32_t)(uint16_t)bMin | ((uint32_t)(uint16_t)bMax << 16);
            }
        }

        if (stMode == 2) {
            float e1z = v1->sz - v0->sz, e2z = v2->sz - v0->sz;
            float e1y = v2->sy - v0->sy, e2y = v1->sy - v0->sy;
            float e1x = v1->sx - v0->sx, e2x = v2->sx - v0->sx;
            int isFlatTri;
            if (stHasFog) {
                vc0 = gl_pre_apply_fog_bgra(vc0, stFogCol32, v0->fog);
                vc1 = gl_pre_apply_fog_bgra(vc1, stFogCol32, v1->fog);
                vc2 = gl_pre_apply_fog_bgra(vc2, stFogCol32, v2->fog);
                vcFlat = gl_pre_apply_fog_bgra(vcFlat, stFogCol32, pr->v[2].fog);
            }
            isFlatTri = (stIsFlagFlat || (vc0 == vc1 && vc0 == vc2));
            ddx_z = (e1z * e1y - e2z * e2y) * invDenom;
            ddy_z = (e2z * e1x - e1z * e2x) * invDenom;
            if (stHasOffset) {
                float maxSlope = gl_maxf(GL_PRE_FABSF(ddx_z), GL_PRE_FABSF(ddy_z));
                zBias = maxSlope * stPolyOffF + stPolyOffU;
            }
            dz6Dx = GL_PRE_FTOI(ddx_z * 64.0f);
            dxA = (float)triMinX + 0.5f - v0->sx;
            dyA = (float)triMinY + 0.5f - v0->sy;
            z0b = v0->sz + zBias; z1b = v1->sz + zBias; z2b = v2->sz + zBias;
            zTriMin = z0b + ddx_z * dxA + ddy_z * dyA;
            if (!(gl_f2u(z0b + 0.0f) <= 0x4B7FFFFFu &&
                  gl_f2u(z1b + 0.0f) <= 0x4B7FFFFFu &&
                  gl_f2u(z2b + 0.0f) <= 0x4B7FFFFFu &&
                  gl_fabs_lt_u(ddx_z, 0x4B000000u) && gl_fabs_lt_u(ddy_z, 0x4B000000u) &&
                  gl_fabs_lt_u(zTriMin, 0x4B800000u))) {
                continue;
            }
            triW = triMaxX - triMinX;
            triH = triMaxY - triMinY;
            z6Anchor = GL_PRE_FTOI(zTriMin * 64.0f) + 32;
            dz6Dy = GL_PRE_FTOI(ddy_z * 64.0f);
            if ((uint32_t)(dz6Dx + 32768) <= 65536u &&
                (uint32_t)(dz6Dy + 32768) <= 65536u &&
                (uint32_t)z6Anchor <= 0x40000000u &&
                triW <= 4096 && triH <= 4096) {
                int32_t adzX = (dz6Dx < 0) ? -dz6Dx : dz6Dx;
                int32_t adzY = (dz6Dy < 0) ? -dz6Dy : dz6Dy;
                int32_t zSpan = adzX * triW + adzY * triH;
                if (z6Anchor >= zSpan && z6Anchor + zSpan <= 0x40000000) {
                    zNonNeg = 1;
                }
            } else {
                int64_t adzX = (dz6Dx < 0) ? -(int64_t)dz6Dx : (int64_t)dz6Dx;
                int64_t adzY = (dz6Dy < 0) ? -(int64_t)dz6Dy : (int64_t)dz6Dy;
                int64_t spanZ = adzX * (int64_t)triW;
                int64_t heightZ = adzY * (int64_t)triH;
                if (spanZ < 0x1FFFFFFF && heightZ < 0x1FFFFFFF &&
                    (int64_t)z6Anchor - spanZ - heightZ >= 0 &&
                    (int64_t)z6Anchor + spanZ + heightZ <= 0x40000000) {
                    zNonNeg = 1;
                }
            }
            if (!zNonNeg) continue;

            pre->lx0 = lx0; pre->ldx0 = ldx0;
            pre->rx0 = rx0; pre->rdx0 = rdx0;
            pre->ex1 = ex1; pre->edx1 = edx1;
            pre->triMinX = (int16_t)triMinX;
            pre->triMaxX = (int16_t)triMaxX;
            pre->triMinY = (int16_t)hMinY;
            pre->triMaxY = (int16_t)hMaxY;
            pre->z6Anchor = z6Anchor + dyH * dz6Dy;
            pre->dz6Dx = dz6Dx;
            pre->dz6Dy = dz6Dy;
            pre->basePx = NULL;
            pre->wShift = 0u;
            pre->blendMode = 0u;
            pre->fogMode = 0u;
            pre->constAlpha = 0u;
            pre->mipBucket = 0u;
            pre->isLess = (uint8_t)stIsLess;

            if (isFlatTri) {
                pre->fogCol32 = vcFlat;
                pre->kind = IGFXGL_PREK_FLAT_UNTEX;
                pre->flags = (uint8_t)(IGFXGL_PREF_VALID | IGFXGL_PREF_Z_NONNEG |
                                       ((nL == 2) ? IGFXGL_PREF_TWO_LEFT : 0u));
            } else {
                float r0 = (float)((vc0 >> 16) & 0xFFu);
                float g0 = (float)((vc0 >>  8) & 0xFFu);
                float b0 = (float)( vc0        & 0xFFu);
                float er1 = (float)((vc1 >> 16) & 0xFFu) - r0, er2 = (float)((vc2 >> 16) & 0xFFu) - r0;
                float eg1 = (float)((vc1 >>  8) & 0xFFu) - g0, eg2 = (float)((vc2 >>  8) & 0xFFu) - g0;
                float eb1 = (float)( vc1        & 0xFFu) - b0, eb2 = (float)( vc2        & 0xFFu) - b0;
                float drx = (er1 * e1y - er2 * e2y) * invDenom, dry = (er2 * e1x - er1 * e2x) * invDenom;
                float dgx = (eg1 * e1y - eg2 * e2y) * invDenom, dgy = (eg2 * e1x - eg1 * e2x) * invDenom;
                float dbx = (eb1 * e1y - eb2 * e2y) * invDenom, dby = (eb2 * e1x - eb1 * e2x) * invDenom;
                float rA = r0 + drx * dxA + dry * dyA;
                float gA = g0 + dgx * dxA + dgy * dyA;
                float bA = b0 + dbx * dxA + dby * dyA;
                int unifA = ((((vc0 ^ vc1) | (vc0 ^ vc2)) & 0xFF000000u) == 0u);
                if (!(gl_fabs_lt_u(rA, 0x46800000u) && gl_fabs_lt_u(gA, 0x46800000u) &&
                      gl_fabs_lt_u(bA, 0x46800000u) &&
                      gl_fabs_lt_u(drx, 0x46800000u) && gl_fabs_lt_u(dry, 0x46800000u) &&
                      gl_fabs_lt_u(dgx, 0x46800000u) && gl_fabs_lt_u(dgy, 0x46800000u) &&
                      gl_fabs_lt_u(dbx, 0x46800000u) && gl_fabs_lt_u(dby, 0x46800000u))) {
                    continue;
                }
                {
                    int32_t drDx = GL_PRE_FTOI(drx * 65536.0f), drDy = GL_PRE_FTOI(dry * 65536.0f);
                    int32_t dgDx = GL_PRE_FTOI(dgx * 65536.0f), dgDy = GL_PRE_FTOI(dgy * 65536.0f);
                    int32_t dbDx = GL_PRE_FTOI(dbx * 65536.0f), dbDy = GL_PRE_FTOI(dby * 65536.0f);
                    pre->u16Anchor  = (uint32_t)((GL_PRE_FTOI(rA * 65536.0f) + 32768) + dyH * drDy);
                    pre->du16Dx     = (uint32_t)drDx;
                    pre->du16Dy     = (uint32_t)drDy;
                    pre->v16Anchor  = (uint32_t)((GL_PRE_FTOI(gA * 65536.0f) + 32768) + dyH * dgDy);
                    pre->dv16Dx     = (uint32_t)dgDx;
                    pre->dv16Dy     = (uint32_t)dgDy;
                    pre->fg16Anchor = (GL_PRE_FTOI(bA * 65536.0f) + 32768) + dyH * dbDy;
                    pre->dfg16Dx    = dbDx;
                    pre->dfg16Dy    = dbDy;
                }
                if (unifA) {
                    pre->wMask = 0u; pre->hMask = 0u;
                    pre->fogCol32 = vc0 & 0xFF000000u;
                } else {
                    float a0c = (float)((vc0 >> 24) & 0xFFu);
                    float ea1 = (float)((vc1 >> 24) & 0xFFu) - a0c, ea2 = (float)((vc2 >> 24) & 0xFFu) - a0c;
                    float dax = (ea1 * e1y - ea2 * e2y) * invDenom, day = (ea2 * e1x - ea1 * e2x) * invDenom;
                    float aA = a0c + dax * dxA + day * dyA;
                    if (!(gl_fabs_lt_u(aA, 0x46800000u) &&
                          gl_fabs_lt_u(dax, 0x46800000u) && gl_fabs_lt_u(day, 0x46800000u))) {
                        continue;
                    }
                    {
                        int32_t daDx = GL_PRE_FTOI(dax * 65536.0f), daDy = GL_PRE_FTOI(day * 65536.0f);
                        pre->wMask    = (uint32_t)((GL_PRE_FTOI(aA * 65536.0f) + 32768) + dyH * daDy);
                        pre->hMask    = (uint32_t)daDx;
                        pre->fogCol32 = (uint32_t)daDy;
                    }
                }
                pre->kind = IGFXGL_PREK_GOURAUD_UNTEX;
                pre->flags = (uint8_t)(IGFXGL_PREF_VALID | IGFXGL_PREF_Z_NONNEG |
                                       (unifA ? IGFXGL_PREF_OPAQUE_A : 0u) |
                                       ((nL == 2) ? IGFXGL_PREF_TWO_LEFT : 0u));
            }
            continue;
        }

        flatPx = pr->v[2].color;
        fA = (flatPx >> 24) & 0xFFu;
        fR = (flatPx >> 16) & 0xFFu;
        fG = (flatPx >>  8) & 0xFFu;
        fB =  flatPx        & 0xFFu;
        isReplace = (stEnvMode == IGFXGL_REPLACE) ||
                    (stEnvMode == IGFXGL_MODULATE && flatPx == 0xFFFFFFFFu);

        if (stBlendMode == 7) {
            mmxBlendMode = gl_mmx_eff_blend(stBlendMode, stTex0, isReplace ? 0u : 1u,
                                            isReplace, 1u, fA, vc0, vc1, vc2, &mmxConstAlpha);
        } else {
            mmxBlendMode = (uint8_t)stBlendMode;
            mmxConstAlpha = 0u;
        }

        triHasFog = (stHasFog &&
                     !((gl_f2u(v0->fog) - 0x3F800000u) < 0x40000000u &&
                       (gl_f2u(v1->fog) - 0x3F800000u) < 0x40000000u &&
                       (gl_f2u(v2->fog) - 0x3F800000u) < 0x40000000u)) ? 1u : 0u;
        if (triHasFog) {
            uint32_t f0 = (uint32_t)gl_clampi(GL_PRE_FTOI(v0->fog * 255.0f), 0, 255);
            uint32_t f1 = (uint32_t)gl_clampi(GL_PRE_FTOI(v1->fog * 255.0f), 0, 255);
            uint32_t f2 = (uint32_t)gl_clampi(GL_PRE_FTOI(v2->fog * 255.0f), 0, 255);
            uint32_t fMn = (f0 < f1) ? ((f0 < f2) ? f0 : f2) : ((f1 < f2) ? f1 : f2);
            uint32_t fMx = (f0 > f1) ? ((f0 > f2) ? f0 : f2) : ((f1 > f2) ? f1 : f2);
            if (fMx - fMn <= 8u) {
                triFogMode = 1u;
                fConst = ((f0 + f1 + f2 + 1u) * 21846u) >> 16;
            } else {
                triFogMode = 2u;
            }
        }

        #define PGRAD_SETUP(val0, val1, val2, gx, gy) do { \
            float _e1 = (val1) - (val0); \
            float _e2 = (val2) - (val0); \
            (gx) = (_e1 * (v2->sy - v0->sy) - _e2 * (v1->sy - v0->sy)) * invDenom; \
            (gy) = (_e2 * (v1->sx - v0->sx) - _e1 * (v2->sx - v0->sx)) * invDenom; \
        } while (0)

        {
            int zeroRgbEarly = (triFogMode <= 1u &&
                                ((!isReplace && (flatPx & 0x00FFFFFFu) == 0u) ||
                                 (triFogMode == 1u && fConst == 0u && stFogCol32 == 0u)));
            int skipUv = (zeroRgbEarly &&
                          ((mmxBlendMode == 8u && fb->ignoreDstAlpha) ||
                           ((mmxBlendMode == 0u || mmxBlendMode == 6u) && stTex0->isOpaqueAlpha)));
            if (skipUv) {
                autoLvl = 0u;
                lv0 = &stTex0->levels[0];
                if (!lv0->pixels || !lv0->isPow2 || lv0->width == 0u || lv0->height == 0u) {
                    continue;
                }
            } else {
                PGRAD_SETUP(v0->s[0], v1->s[0], v2->s[0], ddx_s_aff, ddy_s_aff);
                PGRAD_SETUP(v0->t[0], v1->t[0], v2->t[0], ddx_t_aff, ddy_t_aff);
                if (stCanAuto) {
                    union { float f; uint32_t u; } us, ut, ur;
                    uint32_t uds = gl_f2u(ddx_s_aff) & 0x7FFFFFFFu;
                    uint32_t uys = gl_f2u(ddy_s_aff) & 0x7FFFFFFFu;
                    uint32_t udt = gl_f2u(ddx_t_aff) & 0x7FFFFFFFu;
                    uint32_t uyt = gl_f2u(ddy_t_aff) & 0x7FFFFFFFu;
                    float du, dv, rhoTri;
                    us.u = (uds >= uys) ? uds : uys;
                    ut.u = (udt >= uyt) ? udt : uyt;
                    du = us.f * stFwL0;
                    dv = ut.f * stFhL0;
                    ur.u = (gl_f2u(du) >= gl_f2u(dv)) ? gl_f2u(du) : gl_f2u(dv);
                    rhoTri = ur.f;
                    autoLvl = gl_mip_level_from_rho(rhoTri, stTex0->autoMipMax);
                    if (autoLvl == 0u && gl_f2u(rhoTri) > 0x3F800000u && stTex0->autoMipMax >= 1u) autoLvl = 1u;
                    lv0 = &stTex0->levels[autoLvl];
                    if (!lv0->pixels || lv0->width == 0u || lv0->height == 0u) {
                        lv0 = &stTex0->levels[0];
                        autoLvl = 0u;
                    }
                    if (!stFilterDiff || autoLvl > 0u || gl_f2u(rhoTri) <= 0x3F800000u) {
                        linear0 = (autoLvl >= 1u) ? 0 : (stTex0->magFilter == IGFXGL_LINEAR);
                        lvlOk = 1;
                    }
                } else {
                    autoLvl = 0u;
                    lv0 = &stTex0->levels[0];
                    linear0 = (stTex0->magFilter == IGFXGL_LINEAR);
                    lvlOk = 1;
                }
                if (!lvlOk || linear0 || !lv0->pixels || !lv0->isPow2 ||
                    lv0->width == 0u || lv0->height == 0u) {
                    continue;
                }

                {
                    float iwMin = gl_minf(v0->invW, gl_minf(v1->invW, v2->invW));
                    float iwMax = gl_maxf(v0->invW, gl_maxf(v1->invW, v2->invW));
                    float sMin = gl_minf(v0->s[0], gl_minf(v1->s[0], v2->s[0]));
                    float sMax = gl_maxf(v0->s[0], gl_maxf(v1->s[0], v2->s[0]));
                    float tMin = gl_minf(v0->t[0], gl_minf(v1->t[0], v2->t[0]));
                    float tMax = gl_maxf(v0->t[0], gl_maxf(v1->t[0], v2->t[0]));
                    float uvSpan = gl_maxf((sMax - sMin) * (float)lv0->width,
                                           (tMax - tMin) * (float)lv0->height);
                    if (!((gl_f2u(iwMin) - 0x358637BEu) < (0x7F800000u - 0x358637BEu) &&
                          (iwMax - iwMin) * uvSpan <= 10.0f * iwMin &&
                          gl_fabs_lt_u(sMin, 0x46800000u) && gl_fabs_lt_u(sMax, 0x46800000u) &&
                          gl_fabs_lt_u(tMin, 0x46800000u) && gl_fabs_lt_u(tMax, 0x46800000u))) {
                        continue;
                    }
                }
            }

            PGRAD_SETUP(v0->sz, v1->sz, v2->sz, ddx_z, ddy_z);
            if (stHasOffset) {
                float maxSlope = gl_maxf(GL_PRE_FABSF(ddx_z), GL_PRE_FABSF(ddy_z));
                zBias = maxSlope * stPolyOffF + stPolyOffU;
            }
            dz6Dx = GL_PRE_FTOI(ddx_z * 64.0f);
            dxA = (float)triMinX + 0.5f - v0->sx;
            dyA = (float)triMinY + 0.5f - v0->sy;
            z0b = v0->sz + zBias; z1b = v1->sz + zBias; z2b = v2->sz + zBias;
            zTriMin = z0b + ddx_z * dxA + ddy_z * dyA;
            if (!(gl_f2u(z0b + 0.0f) <= 0x4B7FFFFFu &&
                  gl_f2u(z1b + 0.0f) <= 0x4B7FFFFFu &&
                  gl_f2u(z2b + 0.0f) <= 0x4B7FFFFFu &&
                  gl_fabs_lt_u(ddx_z, 0x4B000000u) && gl_fabs_lt_u(ddy_z, 0x4B000000u) &&
                  gl_fabs_lt_u(zTriMin, 0x4B800000u))) {
                continue;
            }
            triW = triMaxX - triMinX;
            triH = triMaxY - triMinY;
            z6Anchor = GL_PRE_FTOI(zTriMin * 64.0f) + 32;
            dz6Dy = GL_PRE_FTOI(ddy_z * 64.0f);
            if ((uint32_t)(dz6Dx + 32768) <= 65536u &&
                (uint32_t)(dz6Dy + 32768) <= 65536u &&
                (uint32_t)z6Anchor <= 0x40000000u &&
                triW <= 4096 && triH <= 4096) {
                int32_t adzX = (dz6Dx < 0) ? -dz6Dx : dz6Dx;
                int32_t adzY = (dz6Dy < 0) ? -dz6Dy : dz6Dy;
                int32_t zSpan = adzX * triW + adzY * triH;
                if (z6Anchor >= zSpan && z6Anchor + zSpan <= 0x40000000) {
                    zNonNeg = 1;
                }
            } else {
                int64_t adzX = (dz6Dx < 0) ? -(int64_t)dz6Dx : (int64_t)dz6Dx;
                int64_t adzY = (dz6Dy < 0) ? -(int64_t)dz6Dy : (int64_t)dz6Dy;
                int64_t spanZ = adzX * (int64_t)triW;
                int64_t heightZ = adzY * (int64_t)triH;
                if (!(spanZ < 0x1FFFFFFF && heightZ < 0x1FFFFFFF &&
                      (int64_t)z6Anchor + spanZ + heightZ < 0x7FFFFFFF &&
                      (int64_t)z6Anchor - spanZ - heightZ > -0x7FFFFFFF)) {
                    continue;
                }
                if ((int64_t)z6Anchor - spanZ - heightZ >= 0 &&
                    (int64_t)z6Anchor + spanZ + heightZ <= 0x40000000) {
                    zNonNeg = 1;
                }
            }

            if (skipUv) {
                if (!zNonNeg) continue;
                u16Anchor = du16Dx = du16Dy = 0u;
                v16Anchor = dv16Dx = dv16Dy = 0u;
            } else {
#ifdef GL_PRE_USE_SSE2_RCP
                __m128 fwh = _mm_mul_ps(_mm_setr_ps((float)lv0->width, (float)lv0->width,
                                                    (float)lv0->height, (float)lv0->height),
                                        _mm_set1_ps(65536.0f));
                __m128 dduv = _mm_mul_ps(_mm_setr_ps(ddx_s_aff, ddy_s_aff, ddx_t_aff, ddy_t_aff), fwh);
                __m128 uv0 = _mm_mul_ps(_mm_setr_ps(v0->s[0], 0.0f, v0->t[0], 0.0f), fwh);
                __m128 uvA = _mm_add_ps(uv0,
                             _mm_add_ps(_mm_mul_ps(dduv, _mm_set1_ps(dxA)),
                                        _mm_mul_ps(_mm_shuffle_ps(dduv, dduv, 0xF5), _mm_set1_ps(dyA))));
                __m128 absM = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
                __m128 lim = _mm_castsi128_ps(_mm_set1_epi32(0x4EEE6B28));
                __m128i dduvI, uvAI;
                (void)fw0; (void)fh0; (void)ddx_u; (void)ddy_u; (void)ddx_v; (void)ddy_v; (void)uA; (void)vA;
                if (_mm_movemask_ps(_mm_cmplt_ps(_mm_and_ps(dduv, absM), lim)) != 0xF ||
                    (_mm_movemask_ps(_mm_cmplt_ps(_mm_and_ps(uvA, absM), lim)) & 0x5) != 0x5) {
                    continue;
                }
                if (triFogMode == 2u) {
                    float fA0;
                    PGRAD_SETUP(v0->fog, v1->fog, v2->fog, ddx_f, ddy_f);
                    fA0 = v0->fog + ddx_f * dxA + ddy_f * dyA;
                    if (!(gl_fabs_lt_u(fA0, 0x42800000u) && gl_fabs_lt_u(ddx_f, 0x42800000u) && gl_fabs_lt_u(ddy_f, 0x42800000u))) {
                        continue;
                    }
                    dfg16Dx = GL_PRE_FTOI(ddx_f * 16711680.0f);
                    dfg16Dy = GL_PRE_FTOI(ddy_f * 16711680.0f);
                    fg16Anchor = (GL_PRE_FTOI(fA0 * 16711680.0f) + 32768) + dyH * dfg16Dy;
                }
                dduvI = _mm_cvtps_epi32(dduv);
                uvAI = _mm_cvtps_epi32(uvA);
                du16Dx = (uint32_t)_mm_cvtsi128_si32(dduvI);
                du16Dy = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(dduvI, 0x55));
                dv16Dx = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(dduvI, 0xAA));
                dv16Dy = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(dduvI, 0xFF));
                u16Anchor = (uint32_t)_mm_cvtsi128_si32(uvAI) + (uint32_t)dyH * du16Dy;
                v16Anchor = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(uvAI, 0xAA)) + (uint32_t)dyH * dv16Dy;
#else
                fw0 = (float)lv0->width * 65536.0f;
                fh0 = (float)lv0->height * 65536.0f;
                ddx_u = ddx_s_aff * fw0;
                ddy_u = ddy_s_aff * fw0;
                ddx_v = ddx_t_aff * fh0;
                ddy_v = ddy_t_aff * fh0;
                uA = v0->s[0] * fw0 + ddx_u * dxA + ddy_u * dyA;
                vA = v0->t[0] * fh0 + ddx_v * dxA + ddy_v * dyA;
                if (!(gl_fabs_lt_u(uA, 0x4EEE6B28u) && gl_fabs_lt_u(ddx_u, 0x4EEE6B28u) && gl_fabs_lt_u(ddy_u, 0x4EEE6B28u) &&
                      gl_fabs_lt_u(vA, 0x4EEE6B28u) && gl_fabs_lt_u(ddx_v, 0x4EEE6B28u) && gl_fabs_lt_u(ddy_v, 0x4EEE6B28u))) {
                    continue;
                }
                if (triFogMode == 2u) {
                    float fA0;
                    PGRAD_SETUP(v0->fog, v1->fog, v2->fog, ddx_f, ddy_f);
                    fA0 = v0->fog + ddx_f * dxA + ddy_f * dyA;
                    if (!(gl_fabs_lt_u(fA0, 0x42800000u) && gl_fabs_lt_u(ddx_f, 0x42800000u) && gl_fabs_lt_u(ddy_f, 0x42800000u))) {
                        continue;
                    }
                    dfg16Dx = GL_PRE_FTOI(ddx_f * 16711680.0f);
                    dfg16Dy = GL_PRE_FTOI(ddy_f * 16711680.0f);
                    fg16Anchor = (GL_PRE_FTOI(fA0 * 16711680.0f) + 32768) + dyH * dfg16Dy;
                }
                du16Dx = (uint32_t)GL_PRE_FTOI(ddx_u);
                du16Dy = (uint32_t)GL_PRE_FTOI(ddy_u);
                u16Anchor = (uint32_t)GL_PRE_FTOI(uA) + (uint32_t)dyH * du16Dy;
                dv16Dx = (uint32_t)GL_PRE_FTOI(ddx_v);
                dv16Dy = (uint32_t)GL_PRE_FTOI(ddy_v);
                v16Anchor = (uint32_t)GL_PRE_FTOI(vA) + (uint32_t)dyH * dv16Dy;
#endif
            }
            #undef PGRAD_SETUP

            gl_mmx_fill_comb(isReplace, 1u, triFogMode, fConst, fR, fG, fB, fA,
                             stFogRB, stFogG, pre->combMul, pre->combAdd);

            pre->lx0 = lx0; pre->ldx0 = ldx0;
            pre->rx0 = rx0; pre->rdx0 = rdx0;
            pre->ex1 = ex1; pre->edx1 = edx1;
            pre->triMinX = (int16_t)triMinX;
            pre->triMaxX = (int16_t)triMaxX;
            pre->triMinY = (int16_t)hMinY;
            pre->triMaxY = (int16_t)hMaxY;
            pre->z6Anchor = z6Anchor + dyH * dz6Dy;
            pre->dz6Dx = dz6Dx;
            pre->dz6Dy = dz6Dy;
            pre->u16Anchor = u16Anchor;
            pre->du16Dx = du16Dx;
            pre->du16Dy = du16Dy;
            pre->v16Anchor = v16Anchor;
            pre->dv16Dx = dv16Dx;
            pre->dv16Dy = dv16Dy;
            pre->fg16Anchor = fg16Anchor;
            pre->dfg16Dx = dfg16Dx;
            pre->dfg16Dy = dfg16Dy;
            {
                int useMorton = (lv0->mortonPixels != NULL);
                pre->basePx = useMorton ? lv0->mortonPixels : lv0->pixels;
                pre->wMask = lv0->wMask;
                pre->hMask = lv0->hMask;
                pre->fogCol32 = stFogCol32;
                pre->wShift = lv0->wShift;
                pre->blendMode = mmxBlendMode;
                pre->fogMode = triFogMode;
                pre->constAlpha = mmxConstAlpha;
                pre->mipBucket = (uint8_t)((autoLvl >= 3u) ? 3u : autoLvl);
                pre->kind = IGFXGL_PREK_TEX0;
                pre->isLess = 1u;

                preFlags = IGFXGL_PREF_VALID;
                if (nL == 2) preFlags |= IGFXGL_PREF_TWO_LEFT;
                if (useMorton) preFlags |= IGFXGL_PREF_MORTON;
                if (zNonNeg) preFlags |= IGFXGL_PREF_Z_NONNEG;
                if (skipUv) preFlags |= IGFXGL_PREF_ZERO_RGB;
                if (stTex0->isOpaqueAlpha) preFlags |= IGFXGL_PREF_OPAQUE_A;
            }
        }
        if (triFogMode <= 1u &&
            pre->combMul[0] == 256u && pre->combMul[1] == 256u &&
            pre->combMul[2] == 256u && pre->combMul[3] == 256u &&
            pre->combAdd[0] == 128u && pre->combAdd[1] == 128u &&
            pre->combAdd[2] == 128u && pre->combAdd[3] == 128u) {
            preFlags |= IGFXGL_PREF_IDENT_COMB;
        }
        pre->flags = preFlags;
    }
    (void)stFlags;
}
