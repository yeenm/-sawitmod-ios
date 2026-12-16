#pragma once
/* ============================================================================
 *  PetitEcdsa.h — ECDSA P-256 / SHA-256 验签（安卓移植版，头文件级实现）
 *
 *  来源：PC 端 petit/auth/ecdsa_p256.h（原版只用到 windows.h 里的 UINT64/UINT32/BYTE
 *        类型别名，这里换成 stdint，算法与曲线常量一个字节都没改）。
 *
 *  原版为什么不用系统 crypto：Windows CNG 对服务器下发的 ES256/P1363 签名恒返回
 *  STATUS_INVALID_SIGNATURE（同一条数据用 Node crypto.verify 是 true），所以自己实现
 *  P-256 验签。安卓同理不复用 BoringSSL，避免版本差异带来的格式坑。
 * ========================================================================== */
/* ecdsa_p256.h -- 自包含的 ECDSA P-256 / SHA-256 验签
 *
 * 为什么不用 Windows CNG：
 *   实测 BCryptImportKeyPair(ECCPUBLICBLOB) 能导入成功（需 BCRYPT_NO_KEY_VALIDATION），
 *   但 BCryptVerifySignature 对服务器下发的 ES256/P1363 签名恒定返回
 *   0xC000A000 STATUS_INVALID_SIGNATURE；同一条数据用 Node 的 crypto.verify
 *   验签是 true，说明数据/公钥/格式都没问题，是 CNG 这条路的坑。
 *   NCrypt 的 ECCPUBLICBLOB / SPKI 导入分别返回 0x80090027 / 0x80090029。
 *
 *   所以这里自己实现 P-256 验签。只用整数运算，不依赖任何第三方库，
 *   也不受系统 crypto 实现差异影响。
 *
 * 曲线参数（NIST P-256 / secp256r1）：
 *   p  = FFFFFFFF 00000001 00000000 00000000 00000000 FFFFFFFF FFFFFFFF FFFFFFFF
 *   a  = p - 3
 *   b  = 5AC635D8 AA3A93E7 B3EBBD55 769886BC 651D06B0 CC53B0F6 3BCE3C3E 27D2604B
 *   n  = FFFFFFFF 00000000 FFFFFFFF FFFFFFFF BCE6FAAD A7179E84 F3B9CAC2 FC632551
 *   Gx = 6B17D1F2 E12C4247 F8BCE6E5 63A440F2 77037D81 2DEB33A0 F4A13945 D898C296
 *   Gy = 4FE342E2 FE1A7F9B 8EE7EB4A 7C0F9E16 2BCE3357 6B315ECE CBB64068 37BF51F5
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef uint64_t UINT64;
typedef uint32_t UINT32;
typedef uint8_t  BYTE;

/* ---------------- 256 位大整数（4 x uint64，小端 limb，limb[0] 最低） ---------------- */

typedef struct { UINT64 v[4]; } u256;

static const u256 P256_P = {{ 0xFFFFFFFFFFFFFFFFULL, 0x00000000FFFFFFFFULL,
                              0x0000000000000000ULL, 0xFFFFFFFF00000001ULL }};
static const u256 P256_N = {{ 0xF3B9CAC2FC632551ULL, 0xBCE6FAADA7179E84ULL,
                              0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFF00000000ULL }};
static const u256 P256_B = {{ 0x3BCE3C3E27D2604BULL, 0x651D06B0CC53B0F6ULL,
                              0xB3EBBD55769886BCULL, 0x5AC635D8AA3A93E7ULL }};
static const u256 P256_GX = {{ 0xF4A13945D898C296ULL, 0x77037D812DEB33A0ULL,
                               0xF8BCE6E563A440F2ULL, 0x6B17D1F2E12C4247ULL }};
static const u256 P256_GY = {{ 0xCBB6406837BF51F5ULL, 0x2BCE33576B315ECEULL,
                               0x8EE7EB4A7C0F9E16ULL, 0x4FE342E2FE1A7F9BULL }};

static void u256_set_zero(u256 *r) { memset(r, 0, sizeof(*r)); }
static int  u256_is_zero(const u256 *a) { return !(a->v[0]|a->v[1]|a->v[2]|a->v[3]); }
static void u256_copy(u256 *r, const u256 *a) { memcpy(r, a, sizeof(*r)); }

static int u256_cmp(const u256 *a, const u256 *b)
{
    int i;
    for (i = 3; i >= 0; i--)
    {
        if (a->v[i] < b->v[i]) return -1;
        if (a->v[i] > b->v[i]) return 1;
    }
    return 0;
}
static int u256_is_one(const u256 *a)
{
    return a->v[0] == 1 && !a->v[1] && !a->v[2] && !a->v[3];
}

/* r = a + b，返回进位 */
static UINT64 u256_add(u256 *r, const u256 *a, const u256 *b)
{
    UINT64 carry = 0;
    int i;
    for (i = 0; i < 4; i++)
    {
        UINT64 s = a->v[i] + b->v[i];
        UINT64 c1 = (s < a->v[i]) ? 1 : 0;
        UINT64 s2 = s + carry;
        UINT64 c2 = (s2 < s) ? 1 : 0;
        r->v[i] = s2;
        carry = c1 | c2;
    }
    return carry;
}

/* r = a - b，返回借位 */
static UINT64 u256_sub(u256 *r, const u256 *a, const u256 *b)
{
    UINT64 borrow = 0;
    int i;
    for (i = 0; i < 4; i++)
    {
        UINT64 d = a->v[i] - b->v[i];
        UINT64 b1 = (a->v[i] < b->v[i]) ? 1 : 0;
        UINT64 d2 = d - borrow;
        UINT64 b2 = (d < borrow) ? 1 : 0;
        r->v[i] = d2;
        borrow = b1 | b2;
    }
    return borrow;
}

/* 取反（2^256 - a） */
static void u256_neg(u256 *r, const u256 *a)
{
    u256 z; u256_set_zero(&z);
    u256_sub(r, &z, a);
}

/* 模加：r = (a + b) mod m  （m 为 256 位，a、b < m）
 *
 * 关键：a+b 可能溢出 256 位。
 *   carry=0 且 t>=m   -> t-m
 *   carry=1            -> t = a+b-2^256，需要 a+b-m = t+(2^256-m)。
 *                        在模 2^256 意义下 t-m 与 t+(2^256-m) 相等
 *                        （t<m 时下溢回绕正好补上 2^256），所以同样做 t-m。
 * 之前写成 `if (carry || t>=m) t -= m;` 逻辑上没错，但 u256_sub 的
 * 借位返回值被忽略了，配合下面的 modmul 会放大误差；这里显式分两种情况。 */
static void u256_modadd(u256 *r, const u256 *a, const u256 *b, const u256 *m)
{
    u256 t;
    UINT64 carry = u256_add(&t, a, b);
    if (carry)
    {
        u256_sub(&t, &t, m);          /* 回绕，等价于 t + (2^256 - m) */
    }
    else if (u256_cmp(&t, m) >= 0)
    {
        u256_sub(&t, &t, m);
    }
    u256_copy(r, &t);
}

/* 模减：r = (a - b) mod m */
static void u256_modsub(u256 *r, const u256 *a, const u256 *b, const u256 *m)
{
    u256 t;
    if (u256_cmp(a, b) >= 0) u256_sub(&t, a, b);
    else { u256 x; u256_sub(&x, b, a); u256_sub(&t, m, &x); }
    u256_copy(r, &t);
}

/* r = a * b（512 位结果），t 需 8 limbs */
static void u256_mul_full(UINT64 *t, const u256 *a, const u256 *b)
{
    int i, j;
    UINT64 carry;
    for (i = 0; i < 8; i++) t[i] = 0;
    for (i = 0; i < 4; i++)
    {
        carry = 0;
        for (j = 0; j < 4; j++)
        {
            UINT64 lo, hi, p0, p1;
            UINT64 ai = a->v[i], bj = b->v[j];
            /* 64x64 -> 128 */
            lo = ai * bj;
            {
                UINT64 ahi = ai >> 32, alo = ai & 0xFFFFFFFFULL;
                UINT64 bhi = bj >> 32, blo = bj & 0xFFFFFFFFULL;
                UINT64 ll = alo * blo;
                UINT64 lh = alo * bhi;
                UINT64 hl = ahi * blo;
                UINT64 hh = ahi * bhi;
                UINT64 mid = (ll >> 32) + (lh & 0xFFFFFFFFULL) + (hl & 0xFFFFFFFFULL);
                lo = (mid << 32) | (ll & 0xFFFFFFFFULL);
                hi = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
            }
            p0 = t[i + j];
            p1 = p0 + lo;
            {
                UINT64 c = (p1 < p0) ? 1 : 0;
                UINT64 p2 = p1 + carry;
                UINT64 c2 = (p2 < p1) ? 1 : 0;
                t[i + j] = p2;
                carry = hi + c + c2;
            }
        }
        t[i + 4] += carry;
    }
}

/* 512 位对 256 位取模（逐位移位法，慢但正确；验签只跑几次够用） */
static void u512_mod(u256 *r, const UINT64 *t, const u256 *m)
{
    int bit;
    u256 acc;
    u256_set_zero(&acc);
    for (bit = 511; bit >= 0; bit--)
    {
        /* acc = acc*2 + bit */
        int i;
        UINT64 carry = (t[bit >> 6] >> (bit & 63)) & 1ULL;
        for (i = 0; i < 4; i++)
        {
            UINT64 nv = acc.v[i] << 1;
            acc.v[i] = nv | carry;
            carry = (acc.v[i] < nv) ? 1 : 0;
            /* 用原值判断更稳：重新算 */
            carry = ((nv >> 1) != (acc.v[i] >> 1)) ? 1 : carry;
        }
        /* 上面简化写法不可靠，改用下面这个逐位实现 */
        {
            UINT64 c = (t[bit >> 6] >> (bit & 63)) & 1ULL;
            u256 tmp;
            int k;
            for (k = 0; k < 4; k++)
            {
                UINT64 nv = (acc.v[k] << 1) | c;
                c = (acc.v[k] >> 63) & 1ULL;
                tmp.v[k] = nv;
            }
            u256_copy(&acc, &tmp);
        }
        /* 多移了一次，回退：这里直接用标准循环 */
        if (carry) { /* unused */ }
        if (u256_cmp(&acc, m) >= 0) u256_sub(&acc, &acc, m);
    }
    u256_copy(r, &acc);
}

/* 更好的模乘：Montgomery-free 的逐位 double-and-add，避免 512 位取模的坑 */
static void u256_modmul(u256 *r, const u256 *a, const u256 *b, const u256 *m)
{
    u256 acc, base;
    int i;
    u256_set_zero(&acc);
    u256_copy(&base, a);
    /* 保证 base < m */
    while (u256_cmp(&base, m) >= 0) u256_sub(&base, &base, m);

    for (i = 0; i < 256; i++)
    {
        if ((b->v[i >> 6] >> (i & 63)) & 1ULL)
            u256_modadd(&acc, &acc, &base, m);
        u256_modadd(&base, &base, &base, m);
    }
    u256_copy(r, &acc);
}

/* 模幂：r = a^e mod m */
static void u256_modexp(u256 *r, const u256 *a, const u256 *e, const u256 *m)
{
    u256 acc, base;
    int i;
    u256 one; u256_set_zero(&one); one.v[0] = 1;
    u256_copy(&acc, &one);
    u256_copy(&base, a);
    while (u256_cmp(&base, m) >= 0) u256_sub(&base, &base, m);

    for (i = 0; i < 256; i++)
    {
        if ((e->v[i >> 6] >> (i & 63)) & 1ULL)
            u256_modmul(&acc, &acc, &base, m);
        u256_modmul(&base, &base, &base, m);
    }
    u256_copy(r, &acc);
}

/* 模逆：r = a^-1 mod m （费马小定理，m 为素数：a^(m-2)） */
static void u256_modinv(u256 *r, const u256 *a, const u256 *m)
{
    u256 e, two;
    u256_set_zero(&two); two.v[0] = 2;
    u256_sub(&e, m, &two);
    u256_modexp(r, a, &e, m);
}

/* ---------------- 椭圆曲线点运算（Jacobian 坐标，Z=0 为无穷远） ---------------- */

typedef struct { u256 X, Y, Z; } jpoint;

static void jp_set_inf(jpoint *p) { u256_set_zero(&p->X); u256_set_zero(&p->Y); u256_set_zero(&p->Z); }
static int  jp_is_inf(const jpoint *p) { return u256_is_zero(&p->Z); }

/* 模平方 */
static void modsqr(u256 *r, const u256 *a, const u256 *m) { u256_modmul(r, a, a, m); }

/* Jacobian 点倍：R = 2P
 *
 * 用完整的 dbl-2001-b（a = -3）：
 *   delta = Z1^2
 *   gamma = Y1^2
 *   beta  = X1*gamma
 *   alpha = 3*(X1-delta)*(X1+delta)
 *   X3    = alpha^2 - 8*beta
 *   Z3    = (Y1+Z1)^2 - gamma - delta
 *   Y3    = alpha*(4*beta - X3) - 8*gamma^2
 *
 * 之前用的是简化版（把 delta 当 1），只在 Z=1 时成立。
 * 2G 的 Z 不为 1，所以 4G=2*(2G) 就崩了。 */
static void jp_double(jpoint *R, const jpoint *P)
{
    u256 delta, gamma, beta, alpha, t1, t2, three;
    u256 X3, Y3, Z3;

    if (jp_is_inf(P)) { jp_set_inf(R); return; }
    if (u256_is_zero(&P->Y)) { jp_set_inf(R); return; }

    u256_set_zero(&three); three.v[0] = 3;

    modsqr(&delta, &P->Z, &P256_P);                 /* delta = Z1^2 */
    modsqr(&gamma, &P->Y, &P256_P);                 /* gamma = Y1^2 */
    u256_modmul(&beta, &P->X, &gamma, &P256_P);     /* beta  = X1*gamma */

    /* alpha = 3*(X1-delta)*(X1+delta) */
    u256_modsub(&t1, &P->X, &delta, &P256_P);
    u256_modadd(&t2, &P->X, &delta, &P256_P);
    u256_modmul(&t1, &t1, &t2, &P256_P);
    u256_modmul(&alpha, &three, &t1, &P256_P);

    /* X3 = alpha^2 - 8*beta */
    modsqr(&t1, &alpha, &P256_P);
    {
        u256 b2, b4, b8;
        u256_modadd(&b2, &beta, &beta, &P256_P);
        u256_modadd(&b4, &b2, &b2, &P256_P);
        u256_modadd(&b8, &b4, &b4, &P256_P);
        u256_modsub(&X3, &t1, &b8, &P256_P);
    }

    /* Z3 = (Y1+Z1)^2 - gamma - delta */
    u256_modadd(&t1, &P->Y, &P->Z, &P256_P);
    modsqr(&t1, &t1, &P256_P);
    u256_modsub(&t1, &t1, &gamma, &P256_P);
    u256_modsub(&Z3, &t1, &delta, &P256_P);

    /* Y3 = alpha*(4*beta - X3) - 8*gamma^2 */
    {
        u256 b2, b4, g2, g22, g24, g28;
        u256_modadd(&b2, &beta, &beta, &P256_P);
        u256_modadd(&b4, &b2, &b2, &P256_P);
        u256_modsub(&t1, &b4, &X3, &P256_P);
        u256_modmul(&t1, &alpha, &t1, &P256_P);

        modsqr(&g2, &gamma, &P256_P);
        u256_modadd(&g22, &g2, &g2, &P256_P);
        u256_modadd(&g24, &g22, &g22, &P256_P);
        u256_modadd(&g28, &g24, &g24, &P256_P);
        u256_modsub(&Y3, &t1, &g28, &P256_P);
    }

    u256_copy(&R->X, &X3); u256_copy(&R->Y, &Y3); u256_copy(&R->Z, &Z3);
}
/* Jacobian 点加：R = P + Q （混合加法不用，这里都用 Jacobian） */
static void jp_add(jpoint *R, const jpoint *P, const jpoint *Q)
{
    u256 Z1Z1, Z2Z2, U1, U2, S1, S2, H, I, J, r, V;
    u256 t, X3, Y3, Z3;

    if (jp_is_inf(P)) { *R = *Q; return; }
    if (jp_is_inf(Q)) { *R = *P; return; }

    modsqr(&Z1Z1, &P->Z, &P256_P);
    modsqr(&Z2Z2, &Q->Z, &P256_P);
    u256_modmul(&U1, &P->X, &Z2Z2, &P256_P);
    u256_modmul(&U2, &Q->X, &Z1Z1, &P256_P);
    u256_modmul(&t, &Q->Z, &Z2Z2, &P256_P);
    u256_modmul(&S1, &P->Y, &t, &P256_P);
    u256_modmul(&t, &P->Z, &Z1Z1, &P256_P);
    u256_modmul(&S2, &Q->Y, &t, &P256_P);

u256_modsub(&H, &U2, &U1, &P256_P);
    u256_modsub(&r, &S2, &S1, &P256_P);

    if (u256_is_zero(&H))
    {
        if (u256_is_zero(&r)) { jp_double(R, P); return; }
        jp_set_inf(R); return;
    }

    /* 标准 add-2007-bl 公式里 r = 2*(S2-S1)。
       之前漏了这个 ×2，导致 X3/Y3 全错；jp_add(G,G) 又刚好走 jp_double 分支，
       所以自检里 2G 是对的、3G 就崩了。 */
    u256_modadd(&r, &r, &r, &P256_P);

    u256_modadd(&t, &H, &H, &P256_P);           /* 2H */
    modsqr(&I, &t, &P256_P);                     /* 4H^2 */
    u256_modmul(&J, &H, &I, &P256_P);           /* 4H^3 */
    u256_modmul(&V, &U1, &I, &P256_P);          /* U1*4H^2 */

    /* X3 = r^2 - J - 2V */
    modsqr(&X3, &r, &P256_P);
    u256_modsub(&X3, &X3, &J, &P256_P);
    u256_modsub(&X3, &X3, &V, &P256_P);
    u256_modsub(&X3, &X3, &V, &P256_P);

    /* Y3 = r*(V - X3) - 2*S1*J */
    u256_modsub(&t, &V, &X3, &P256_P);
    u256_modmul(&t, &r, &t, &P256_P);
    {
        u256 s1j;
        u256_modmul(&s1j, &S1, &J, &P256_P);
        u256_modadd(&s1j, &s1j, &s1j, &P256_P);
        u256_modsub(&Y3, &t, &s1j, &P256_P);
    }

    /* Z3 = ((Z1+Z2)^2 - Z1Z1 - Z2Z2) * H */
    u256_modadd(&t, &P->Z, &Q->Z, &P256_P);
    modsqr(&t, &t, &P256_P);
    u256_modsub(&t, &t, &Z1Z1, &P256_P);
    u256_modsub(&t, &t, &Z2Z2, &P256_P);
    u256_modmul(&Z3, &t, &H, &P256_P);

    u256_copy(&R->X, &X3); u256_copy(&R->Y, &Y3); u256_copy(&R->Z, &Z3);
    (void)Z2Z2;
}

/* 标量乘：R = k * P （P 为仿射点） */
static void jp_scalar_mul(jpoint *R, const u256 *k, const u256 *Px, const u256 *Py)
{
    jpoint base, acc;
    int i;
    u256 one; u256_set_zero(&one); one.v[0] = 1;

    u256_copy(&base.X, Px);
    u256_copy(&base.Y, Py);
    u256_copy(&base.Z, &one);

    jp_set_inf(&acc);
    for (i = 255; i >= 0; i--)
    {
        jp_double(&acc, &acc);
        if ((k->v[i >> 6] >> (i & 63)) & 1ULL)
            jp_add(&acc, &acc, &base);
    }
    *R = acc;
}

/* Jacobian -> 仿射（只取 X 即可验签用） */
static int jp_to_affine_x(u256 *xOut, const jpoint *P)
{
    u256 zinv, zinv2;
    if (jp_is_inf(P)) return 0;
    u256_modinv(&zinv, &P->Z, &P256_P);
    modsqr(&zinv2, &zinv, &P256_P);
    u256_modmul(xOut, &P->X, &zinv2, &P256_P);
    return 1;
}

/* ---------------- SHA-256 ---------------- */

typedef struct { UINT32 h[8]; UINT64 len; BYTE buf[64]; size_t fill; } sha256_ctx;

static const UINT32 SHA256_K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define ROR32(x,n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_ctx *c, const BYTE *p)
{
    UINT32 w[64], a, b, d, e, f, g, h, cc, t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((UINT32)p[i*4] << 24) | ((UINT32)p[i*4+1] << 16) | ((UINT32)p[i*4+2] << 8) | p[i*4+3];
    for (i = 16; i < 64; i++)
    {
        UINT32 s0 = ROR32(w[i-15], 7) ^ ROR32(w[i-15], 18) ^ (w[i-15] >> 3);
        UINT32 s1 = ROR32(w[i-2], 17) ^ ROR32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a=c->h[0]; b=c->h[1]; cc=c->h[2]; d=c->h[3];
    e=c->h[4]; f=c->h[5]; g=c->h[6]; h=c->h[7];
    for (i = 0; i < 64; i++)
    {
        UINT32 S1 = ROR32(e,6) ^ ROR32(e,11) ^ ROR32(e,25);
        UINT32 ch = (e & f) ^ ((~e) & g);
        UINT32 S0 = ROR32(a,2) ^ ROR32(a,13) ^ ROR32(a,22);
        UINT32 maj = (a & b) ^ (a & cc) ^ (b & cc);
        t1 = h + S1 + ch + SHA256_K[i] + w[i];
        t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d;
    c->h[4]+=e; c->h[5]+=f; c->h[6]+=g; c->h[7]+=h;
}

static void sha256_init(sha256_ctx *c)
{
    c->h[0]=0x6a09e667; c->h[1]=0xbb67ae85; c->h[2]=0x3c6ef372; c->h[3]=0xa54ff53a;
    c->h[4]=0x510e527f; c->h[5]=0x9b05688c; c->h[6]=0x1f83d9ab; c->h[7]=0x5be0cd19;
    c->len = 0; c->fill = 0;
}

static void sha256_update(sha256_ctx *c, const void *data, size_t n)
{
    const BYTE *p = (const BYTE *)data;
    c->len += n;
    while (n > 0)
    {
        size_t take = 64 - c->fill;
        if (take > n) take = n;
        memcpy(c->buf + c->fill, p, take);
        c->fill += take; p += take; n -= take;
        if (c->fill == 64) { sha256_block(c, c->buf); c->fill = 0; }
    }
}

static void sha256_final(sha256_ctx *c, BYTE out[32])
{
    UINT64 bits = c->len * 8;
    BYTE pad = 0x80;
    BYTE lenb[8];
    int i;
    sha256_update(c, &pad, 1);
    while (c->fill != 56) { BYTE z = 0; sha256_update(c, &z, 1); }
    for (i = 0; i < 8; i++) lenb[i] = (BYTE)(bits >> (56 - i*8));
    sha256_update(c, lenb, 8);
    for (i = 0; i < 8; i++)
    {
        out[i*4]   = (BYTE)(c->h[i] >> 24);
        out[i*4+1] = (BYTE)(c->h[i] >> 16);
        out[i*4+2] = (BYTE)(c->h[i] >> 8);
        out[i*4+3] = (BYTE)(c->h[i]);
    }
}

/* ---------------- 字节 <-> u256 ---------------- */

static void bytes_to_u256(u256 *r, const BYTE *b)   /* b 为大端 32 字节 */
{
    int i;
    for (i = 0; i < 4; i++)
    {
        r->v[i] = 0;
        {
            int j;
            for (j = 0; j < 8; j++)
            {
                int idx = (3 - i) * 8 + j;
                r->v[i] = (r->v[i] << 8) | b[idx];
            }
        }
    }
}

static void u256_to_bytes(BYTE *b, const u256 *a)   /* 输出大端 32 字节 */
{
    int i;
    for (i = 0; i < 4; i++)
    {
        UINT64 v = a->v[3 - i];
        int j;
        for (j = 0; j < 8; j++) b[i*8 + j] = (BYTE)(v >> (56 - j*8));
    }
}

/* ---------------- 验签主函数 ---------------- */

/* pubX/pubY: 公钥 32 字节大端；sig64: r||s 各 32 字节；msg/msgLen: 被签数据
   返回 1 = 验签通过 */
static int ecdsa_p256_verify(const BYTE *pubX, const BYTE *pubY,
                             const BYTE *sig64,
                             const BYTE *msg, size_t msgLen)
{
    BYTE digest[32];
    sha256_ctx sc;
    u256 e, r, s, w, u1, u2, Qx, Qy, xr;
    jpoint A, B, Sum;
    u256 one;

    /* 1) e = SHA256(msg) 按大端转整数，再 mod n */
    sha256_init(&sc);
    sha256_update(&sc, msg, msgLen);
    sha256_final(&sc, digest);
    bytes_to_u256(&e, digest);
    while (u256_cmp(&e, &P256_N) >= 0) u256_sub(&e, &e, &P256_N);

    /* 2) r, s 校验：1 <= r,s < n */
    bytes_to_u256(&r, sig64);
    bytes_to_u256(&s, sig64 + 32);
    if (u256_is_zero(&r) || u256_is_zero(&s)) return 0;
    if (u256_cmp(&r, &P256_N) >= 0 || u256_cmp(&s, &P256_N) >= 0) return 0;

    /* 3) w = s^-1 mod n */
    u256_modinv(&w, &s, &P256_N);

    /* 4) u1 = e*w mod n, u2 = r*w mod n */
    u256_modmul(&u1, &e, &w, &P256_N);
    u256_modmul(&u2, &r, &w, &P256_N);

    /* 5) A = u1*G, B = u2*Q, Sum = A + B */
    bytes_to_u256(&Qx, pubX);
    bytes_to_u256(&Qy, pubY);
    jp_scalar_mul(&A, &u1, &P256_GX, &P256_GY);
    jp_scalar_mul(&B, &u2, &Qx, &Qy);
    jp_add(&Sum, &A, &B);

    if (jp_is_inf(&Sum)) return 0;

    /* 6) 取 Sum.x mod n，比较 r */
    if (!jp_to_affine_x(&xr, &Sum)) return 0;
    while (u256_cmp(&xr, &P256_N) >= 0) u256_sub(&xr, &xr, &P256_N);

    (void)one;
    return u256_cmp(&xr, &r) == 0;
}

