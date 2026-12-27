// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
// RTL8188EEIEEE80211.cpp — 802.11 state machine

#include "RTL8188EEIEEE80211.hpp"
#include "RTL8188EEPCIDevice.hpp"
#include "RTL8188EEUserClient.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <sys/mbuf.h>
#include <string.h>
#include <sys/random.h>

/* Section 119: mach_absolute_time() declared explicitly rather than
 * relying on a transitive include, for the exact same reason as
 * RTL8188EEPCIDevice.cpp's own Section 118 comment -- see that file for
 * the full story of how an implicit/wrong-header assumption about
 * this symbol previously produced a kext that built clean but
 * silently never attached in IORegistry. Matches iokit_shim.h's own
 * kernel-context signature exactly. */
extern "C" uint64_t mach_absolute_time(void);

/* Debug stage checkpoint — logs message only (no sleep). */
#define RTL8188EE_STAGE(fmt, ...) IOLog("rtl8188ee: ---- STAGE: " fmt " ----\n", ##__VA_ARGS__)

/* Chain-safe packet mbuf builder (defined below). */
static mbuf_t rtl8188ee_make_packet_mbuf(const void *src, uint32_t len);

extern "C" {
#include "../compat/rtlwifi_compat.h"

/* Per-packet [rxdatadiag]/[txdatadiag] logging.  It was added for low-rate
 * ping debugging; under real traffic it runs IOLog() for every single frame,
 * which floods the kernel log and slows the data path to a crawl. */
static const bool kVerboseDiag = false;

/* PCI probe/remove — real rtlwifi entry points, confirmed via direct
 * source read (findings.md Section 49.2, Section 40.11.3): declared in
 * pci.c, registered as rtl88ee_driver's .probe/.remove. Note the real
 * teardown function is rtl_pci_disconnect, not *_remove. This project
 * compiles rtlwifi, names that used to be declared here belong to rtl8188ee's
 * struct rtw_dev family and were never defined anywhere in this tree
 * (confirmed: kmutil load reported both as unresolved). */
int  rtl_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id);
void rtl_pci_disconnect(struct pci_dev *pdev);

/* RTL8188EE is a single-chip target (PCI ID 0x8179) — no chip-ID lookup
 * table is needed. rtl88ee_hal_cfg is rtlwifi's single struct rtl_hal_cfg
 * for this chip, confirmed via direct source read of rtl8188ee/sw.c
 * (findings.md Section 40.11: bar_id = 2, name = "rtl88e_pci",
 * write_readback = true; Section 40.11.3: tied to PCI ID 0x8179 via
 * RTL_PCI_DEVICE() in rtl88ee_pci_ids[]). lookup this file previously carried over
 * unmodified from Feixiao — flagged as dead weight for a single-chip
 * target since Section 55.7/59, deleted per Section 78. */
extern const struct rtl_hal_cfg rtl88ee_hal_cfg;

} /* extern "C" */

/* ------------------------------------------------------------------ */
/*  WPA2 cryptographic functions (SHA1, HMAC-SHA1, PBKDF2, PRF)      */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t state[5];
    uint32_t count[2];
    uint8_t buffer[64];
} KERN_SHA1_CTX;

#define rol(value, bits) (((value) << (bits)) | ((value) >> (32 - (bits))))

#define blk0(i) (block->l[i] = (rol(block->l[i], 24) & 0xFF00FF00) | (rol(block->l[i], 8) & 0x00FF00FF))
#define blk(i) (block->l[i & 15] = rol(block->l[(i + 13) & 15] ^ block->l[(i + 8) & 15] ^ block->l[(i + 2) & 15] ^ block->l[i & 15], 1))

#define r0(v,w,x,y,z,i) z += ((w & (x ^ y)) ^ y) + blk0(i) + 0x5A827999 + rol(v, 5); w = rol(w, 30);
#define r1(v,w,x,y,z,i) z += ((w & (x ^ y)) ^ y) + blk(i) + 0x5A827999 + rol(v, 5); w = rol(w, 30);
#define r2(v,w,x,y,z,i) z += (w ^ x ^ y) + blk(i) + 0x6ED9EBA1 + rol(v, 5); w = rol(w, 30);
#define r3(v,w,x,y,z,i) z += (((w | x) & y) | (w & x)) + blk(i) + 0x8F1BBCDC + rol(v, 5); w = rol(w, 30);
#define r4(v,w,x,y,z,i) z += (w ^ x ^ y) + blk(i) + 0xCA62C1D6 + rol(v, 5); w = rol(w, 30);

static void kern_sha1_transform(uint32_t state[5], const uint8_t buffer[64]) {
    uint32_t a, b, c, d, e;
    typedef union {
        uint8_t c[64];
        uint32_t l[16];
    } CHAR64LONG16;
    CHAR64LONG16 block[1];
    memcpy(block, buffer, 64);
    a = state[0]; b = state[1]; c = state[2]; d = state[3]; e = state[4];
    r0(a,b,c,d,e,0);  r0(e,a,b,c,d,1);  r0(d,e,a,b,c,2);  r0(c,d,e,a,b,3);
    r0(b,c,d,e,a,4);  r0(a,b,c,d,e,5);  r0(e,a,b,c,d,6);  r0(d,e,a,b,c,7);
    r0(c,d,e,a,b,8);  r0(b,c,d,e,a,9);  r0(a,b,c,d,e,10); r0(e,a,b,c,d,11);
    r0(d,e,a,b,c,12); r0(c,d,e,a,b,13); r0(b,c,d,e,a,14); r0(a,b,c,d,e,15);
    r1(e,a,b,c,d,16); r1(d,e,a,b,c,17); r1(c,d,e,a,b,18); r1(b,c,d,e,a,19);
    r2(a,b,c,d,e,20); r2(e,a,b,c,d,21); r2(d,e,a,b,c,22); r2(c,d,e,a,b,23);
    r2(b,c,d,e,a,24); r2(a,b,c,d,e,25); r2(e,a,b,c,d,26); r2(d,e,a,b,c,27);
    r2(c,d,e,a,b,28); r2(b,c,d,e,a,29); r2(a,b,c,d,e,30); r2(e,a,b,c,d,31);
    r2(d,e,a,b,c,32); r2(c,d,e,a,b,33); r2(b,c,d,e,a,34); r2(a,b,c,d,e,35);
    r2(e,a,b,c,d,36); r2(d,e,a,b,c,37); r2(c,d,e,a,b,38); r2(b,c,d,e,a,39);
    r3(a,b,c,d,e,40); r3(e,a,b,c,d,41); r3(d,e,a,b,c,42); r3(c,d,e,a,b,43);
    r3(b,c,d,e,a,44); r3(a,b,c,d,e,45); r3(e,a,b,c,d,46); r3(d,e,a,b,c,47);
    r3(c,d,e,a,b,48); r3(b,c,d,e,a,49); r3(a,b,c,d,e,50); r3(e,a,b,c,d,51);
    r3(d,e,a,b,c,52); r3(c,d,e,a,b,53); r3(b,c,d,e,a,54); r3(a,b,c,d,e,55);
    r3(e,a,b,c,d,56); r3(d,e,a,b,c,57); r3(c,d,e,a,b,58); r3(b,c,d,e,a,59);
    r4(a,b,c,d,e,60); r4(e,a,b,c,d,61); r4(d,e,a,b,c,62); r4(c,d,e,a,b,63);
    r4(b,c,d,e,a,64); r4(a,b,c,d,e,65); r4(e,a,b,c,d,66); r4(d,e,a,b,c,67);
    r4(c,d,e,a,b,68); r4(b,c,d,e,a,69); r4(a,b,c,d,e,70); r4(e,a,b,c,d,71);
    r4(d,e,a,b,c,72); r4(c,d,e,a,b,73); r4(b,c,d,e,a,74); r4(a,b,c,d,e,75);
    r4(e,a,b,c,d,76); r4(d,e,a,b,c,77); r4(c,d,e,a,b,78); r4(b,c,d,e,a,79);
    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
}

static void kern_sha1_init(KERN_SHA1_CTX *context) {
    context->state[0] = 0x67452301;
    context->state[1] = 0xEFCDAB89;
    context->state[2] = 0x98BADCFE;
    context->state[3] = 0x10325476;
    context->state[4] = 0xC3D2E1F0;
    context->count[0] = context->count[1] = 0;
}

static void kern_sha1_update(KERN_SHA1_CTX *context, const uint8_t *data, uint32_t len) {
    uint32_t i, j;
    j = context->count[0];
    if ((context->count[0] += len << 3) < j)
        context->count[1]++;
    context->count[1] += (len >> 29);
    j = (j >> 3) & 63;
    if ((j + len) > 63) {
        memcpy(&context->buffer[j], data, (i = 64 - j));
        kern_sha1_transform(context->state, context->buffer);
        for (; i + 63 < len; i += 64) {
            kern_sha1_transform(context->state, &data[i]);
        }
        j = 0;
    } else {
        i = 0;
    }
    memcpy(&context->buffer[j], &data[i], len - i);
}

static void kern_sha1_final(uint8_t digest[20], KERN_SHA1_CTX *context) {
    unsigned char finalcount[8];
    for (int i = 0; i < 8; i++) {
        finalcount[i] = (unsigned char)((context->count[(i >= 4 ? 0 : 1)] >> ((3 - (i & 3)) * 8)) & 255);
    }
    unsigned char c = 0200;
    kern_sha1_update(context, &c, 1);
    while ((context->count[0] & 504) != 448) {
        c = 0;
        kern_sha1_update(context, &c, 1);
    }
    kern_sha1_update(context, finalcount, 8);
    for (int i = 0; i < 20; i++) {
        digest[i] = (uint8_t)((context->state[i >> 2] >> ((3 - (i & 3)) * 8)) & 255);
    }
}

static void kern_hmac_sha1(const uint8_t *key, size_t key_len,
                           const uint8_t *data, size_t data_len,
                           uint8_t mac[20])
{
    KERN_SHA1_CTX ctx;
    uint8_t k_ipad[64] = {};
    uint8_t k_opad[64] = {};
    uint8_t tmp_key[20];

    if (key_len > 64) {
        kern_sha1_init(&ctx);
        kern_sha1_update(&ctx, key, (uint32_t)key_len);
        kern_sha1_final(tmp_key, &ctx);
        key = tmp_key;
        key_len = 20;
    }

    memcpy(k_ipad, key, key_len);
    memcpy(k_opad, key, key_len);

    for (int i = 0; i < 64; i++) {
        k_ipad[i] ^= 0x36;
        k_opad[i] ^= 0x5c;
    }

    kern_sha1_init(&ctx);
    kern_sha1_update(&ctx, k_ipad, 64);
    kern_sha1_update(&ctx, data, (uint32_t)data_len);
    kern_sha1_final(mac, &ctx);

    kern_sha1_init(&ctx);
    kern_sha1_update(&ctx, k_opad, 64);
    kern_sha1_update(&ctx, mac, 20);
    kern_sha1_final(mac, &ctx);
}

static void derivePMK(const uint8_t *passphrase, const uint8_t *ssid, size_t ssid_len, uint8_t pmk[32])
{
    size_t pass_len = strlen((const char *)passphrase);
    uint8_t salt[128];
    if (ssid_len > 120) ssid_len = 120;
    memcpy(salt, ssid, ssid_len);

    for (int block = 1; block <= 2; block++) {
        salt[ssid_len]     = (uint8_t)((block >> 24) & 0xff);
        salt[ssid_len + 1] = (uint8_t)((block >> 16) & 0xff);
        salt[ssid_len + 2] = (uint8_t)((block >> 8) & 0xff);
        salt[ssid_len + 3] = (uint8_t)(block & 0xff);

        uint8_t u[20];
        uint8_t t[20];
        kern_hmac_sha1(passphrase, pass_len, salt, ssid_len + 4, u);
        memcpy(t, u, 20);

        for (int iter = 1; iter < 4096; iter++) {
            kern_hmac_sha1(passphrase, pass_len, u, 20, u);
            for (int i = 0; i < 20; i++) {
                t[i] ^= u[i];
            }
        }

        if (block == 1) {
            memcpy(pmk, t, 20);
        } else {
            memcpy(pmk + 20, t, 12);
        }
    }
}

static void derivePTK(const uint8_t pmk[32], const uint8_t anonce[32], const uint8_t snonce[32],
                      const uint8_t spa[6], const uint8_t aa[6], uint8_t ptk[64])
{
    uint8_t min_mac[6], max_mac[6];
    if (memcmp(spa, aa, 6) < 0) {
        memcpy(min_mac, spa, 6);
        memcpy(max_mac, aa, 6);
    } else {
        memcpy(min_mac, aa, 6);
        memcpy(max_mac, spa, 6);
    }

    uint8_t min_nonce[32], max_nonce[32];
    if (memcmp(snonce, anonce, 32) < 0) {
        memcpy(min_nonce, snonce, 32);
        memcpy(max_nonce, anonce, 32);
    } else {
        memcpy(min_nonce, anonce, 32);
        memcpy(max_nonce, snonce, 32);
    }

    uint8_t data[100];
    const char *label = "Pairwise key expansion";
    memcpy(data, label, 22);
    data[22] = 0;
    memcpy(data + 23, min_mac, 6);
    memcpy(data + 29, max_mac, 6);
    memcpy(data + 35, min_nonce, 32);
    memcpy(data + 67, max_nonce, 32);
    size_t data_len = 23 + 6 + 6 + 32 + 32;

    uint8_t hash[20];
    for (int i = 0; i < 4; i++) {
        data[data_len] = (uint8_t)i;
        kern_hmac_sha1(pmk, 32, data, data_len + 1, hash);
        if (i < 3) {
            memcpy(ptk + i * 20, hash, 20);
        } else {
            memcpy(ptk + i * 20, hash, 4);
        }
    }
}

static const uint8_t aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t aes_rsbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static uint8_t aes_xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0));
}

static uint8_t aes_mul(uint8_t x, uint8_t y)
{
    uint8_t r = 0;
    while (y) {
        if (y & 1) r ^= x;
        x = aes_xtime(x);
        y >>= 1;
    }
    return r;
}

static void aes128_key_expand(const uint8_t key[16], uint8_t round_key[176])
{
    static const uint8_t rcon[10] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    memcpy(round_key, key, 16);
    for (int bytes = 16, r = 0; bytes < 176; bytes += 4) {
        uint8_t t[4];
        memcpy(t, round_key + bytes - 4, 4);
        if ((bytes & 15) == 0) {
            uint8_t tmp = t[0];
            t[0] = aes_sbox[t[1]] ^ rcon[r++];
            t[1] = aes_sbox[t[2]];
            t[2] = aes_sbox[t[3]];
            t[3] = aes_sbox[tmp];
        }
        for (int i = 0; i < 4; i++)
            round_key[bytes + i] = round_key[bytes - 16 + i] ^ t[i];
    }
}

static void aes_add_round_key(uint8_t state[16], const uint8_t *rk)
{
    for (int i = 0; i < 16; i++) state[i] ^= rk[i];
}

static void aes_inv_shift_rows(uint8_t s[16])
{
    uint8_t t;
    t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
    t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
    t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
}

static void aes_inv_sub_bytes(uint8_t s[16])
{
    for (int i = 0; i < 16; i++) s[i] = aes_rsbox[s[i]];
}

static void aes_inv_mix_columns(uint8_t s[16])
{
    for (int c = 0; c < 4; c++) {
        uint8_t *p = s + c * 4;
        uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        p[0] = aes_mul(a0, 0x0e) ^ aes_mul(a1, 0x0b) ^ aes_mul(a2, 0x0d) ^ aes_mul(a3, 0x09);
        p[1] = aes_mul(a0, 0x09) ^ aes_mul(a1, 0x0e) ^ aes_mul(a2, 0x0b) ^ aes_mul(a3, 0x0d);
        p[2] = aes_mul(a0, 0x0d) ^ aes_mul(a1, 0x09) ^ aes_mul(a2, 0x0e) ^ aes_mul(a3, 0x0b);
        p[3] = aes_mul(a0, 0x0b) ^ aes_mul(a1, 0x0d) ^ aes_mul(a2, 0x09) ^ aes_mul(a3, 0x0e);
    }
}

static void aes128_decrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
    uint8_t rk[176];
    uint8_t s[16];
    aes128_key_expand(key, rk);
    memcpy(s, in, 16);
    aes_add_round_key(s, rk + 160);
    for (int round = 9; round >= 1; round--) {
        aes_inv_shift_rows(s);
        aes_inv_sub_bytes(s);
        aes_add_round_key(s, rk + round * 16);
        aes_inv_mix_columns(s);
    }
    aes_inv_shift_rows(s);
    aes_inv_sub_bytes(s);
    aes_add_round_key(s, rk);
    memcpy(out, s, 16);
}

static bool aes_unwrap_128(const uint8_t kek[16], const uint8_t *in,
                           uint16_t in_len, uint8_t *out, uint16_t *out_len)
{
    if (in_len < 16 || (in_len & 7))
        return false;

    uint8_t a[8];
    uint8_t r[32][8];
    int n = in_len / 8 - 1;
    if (n <= 0 || n > 32)
        return false;

    memcpy(a, in, 8);
    for (int i = 0; i < n; i++)
        memcpy(r[i], in + 8 + i * 8, 8);

    for (int j = 5; j >= 0; j--) {
        for (int i = n - 1; i >= 0; i--) {
            uint8_t block[16], plain[16];
            uint64_t t = (uint64_t)(n * j + i + 1);
            memcpy(block, a, 8);
            for (int k = 7; k >= 0 && t; k--, t >>= 8)
                block[k] ^= (uint8_t)(t & 0xff);
            memcpy(block + 8, r[i], 8);
            aes128_decrypt_block(kek, block, plain);
            memcpy(a, plain, 8);
            memcpy(r[i], plain + 8, 8);
        }
    }

    static const uint8_t iv[8] = {0xa6,0xa6,0xa6,0xa6,0xa6,0xa6,0xa6,0xa6};
    if (memcmp(a, iv, 8) != 0)
        return false;

    for (int i = 0; i < n; i++)
        memcpy(out + i * 8, r[i], 8);
    *out_len = (uint16_t)(n * 8);
    return true;
}

static bool eapol_mic_ok(const uint8_t kck[16], const uint8_t *eapol,
                         uint32_t eapol_len)
{
    if (eapol_len < 99)
        return false;

    uint8_t *tmp = (uint8_t *)IOMalloc(eapol_len);
    if (!tmp)
        return false;

    memcpy(tmp, eapol, eapol_len);
    uint8_t rx_mic[16];
    memcpy(rx_mic, tmp + 81, sizeof(rx_mic));
    memset(tmp + 81, 0, sizeof(rx_mic));

    uint8_t mic[20];
    kern_hmac_sha1(kck, 16, tmp, eapol_len, mic);
    IOFree(tmp, eapol_len);
    return memcmp(rx_mic, mic, sizeof(rx_mic)) == 0;
}

static bool extract_gtk_from_kde(const uint8_t *key_data, uint16_t key_data_len,
                                 uint8_t gtk[32], uint8_t *gtk_len,
                                 uint8_t *gtk_idx)
{
    const uint8_t rsn_gtk_oui[4] = {0x00, 0x0f, 0xac, 0x01};

    for (uint16_t pos = 0; pos + 2 <= key_data_len; ) {
        uint8_t id = key_data[pos];
        uint8_t len = key_data[pos + 1];
        const uint8_t *body = key_data + pos + 2;
        if (pos + 2 + len > key_data_len)
            break;

        if (id == 0xdd && len >= 6 && memcmp(body, rsn_gtk_oui, 4) == 0) {
            uint8_t key_len = (uint8_t)(len - 6);
            if (key_len > 32)
                return false;
            *gtk_idx = body[4] & 0x3;
            *gtk_len = key_len;
            memcpy(gtk, body + 6, key_len);
            return true;
        }
        pos += 2 + len;
    }

    return false;
}

#undef rol
#undef blk0
#undef blk
#undef r0
#undef r1
#undef r2
#undef r3
#undef r4

/* RTL8188EE PCI ID, confirmed findings.md Section 1/40.11.3: 10EC:8179.
 * No chip-ID lookup table needed for a single-chip target — see the
 * rtl88ee_hal_cfg extern declaration above (Section 78). */
#define RTL8188EE_PCI_DEVICE_ID 0x8179

#define super OSObject
OSDefineMetaClassAndStructors(RTL8188EEIEEE80211, OSObject)

/* ------------------------------------------------------------------ */
/*  Static compat callbacks                                             */
/* ------------------------------------------------------------------ */

void RTL8188EEIEEE80211::compat_rx_frame(void *kext_hw, struct sk_buff *skb)
{
    RTL8188EEIEEE80211 *self = (RTL8188EEIEEE80211 *)kext_hw;
    if (self) self->rxFrame(skb);
}

void RTL8188EEIEEE80211::compat_tx_status(void *kext_hw, struct sk_buff *skb)
{
    RTL8188EEIEEE80211 *self = (RTL8188EEIEEE80211 *)kext_hw;
    if (self) self->txStatus(skb);
    kfree_skb(skb);
}

void RTL8188EEIEEE80211::compat_scan_done(void *kext_hw, bool aborted)
{
    RTL8188EEIEEE80211 *self = (RTL8188EEIEEE80211 *)kext_hw;
    if (self) self->scanDone(aborted);
}

/* ------------------------------------------------------------------ */
/*  Factory / init / free                                               */
/* ------------------------------------------------------------------ */

RTL8188EEIEEE80211 *RTL8188EEIEEE80211::create(RTL8188EEPCIDevice *dev, struct pci_dev *pci)
{
    RTL8188EEIEEE80211 *obj = new RTL8188EEIEEE80211;
    if (obj && !obj->init(dev, pci)) {
        obj->release();
        return nullptr;
    }
    return obj;
}

bool RTL8188EEIEEE80211::init(RTL8188EEPCIDevice *dev, struct pci_dev *pci)
{
    if (!super::init()) return false;
    _parent = dev;
    _pcidev = pci;

    _lock    = IOLockAlloc();
    _bssLock = IOLockAlloc();
    if (!_lock || !_bssLock) return false;

    _connectTC = thread_call_allocate((thread_call_func_t)RTL8188EEIEEE80211::connectTCFn,
                                       (thread_call_param_t)this);
    _manualScanTC = thread_call_allocate((thread_call_func_t)RTL8188EEIEEE80211::manualScanTCFn,
                                          (thread_call_param_t)this);

    /* Install callbacks into compat layer */
    static struct rtlwifi_hw_callbacks cbs = {
        .rx_frame  = RTL8188EEIEEE80211::compat_rx_frame,
        .tx_status = RTL8188EEIEEE80211::compat_tx_status,
        .scan_done = RTL8188EEIEEE80211::compat_scan_done,
    };
    rtlwifi_set_hw_callbacks(&cbs, this);

    /* Set up workloop / timer for state machine */
    _wl = IOWorkLoop::workLoop();
    if (!_wl) return false;

    _gate = IOCommandGate::commandGate(this);
    if (!_gate) return false;
    _wl->addEventSource(_gate);

    _timer = IOTimerEventSource::timerEventSource(this,
        &RTL8188EEIEEE80211::timerFired);
    if (!_timer) return false;
    _wl->addEventSource(_timer);

    /* RX A-MPDU reorder: lock + hole-flush timer.  The timer lives on the
     * RX/interrupt workloop (not _wl) so reorder-released frames and normal RX
     * frames are delivered from the same thread — injectRxFrame's queue+flush
     * is not safe against concurrent callers. */
    _rxBaLock = IOLockAlloc();
    if (!_rxBaLock) return false;
    IOWorkLoop *rxwl = _parent ? _parent->getRxWorkLoop() : nullptr;
    if (!rxwl) return false;
    _reorderTimer = IOTimerEventSource::timerEventSource(this,
        &RTL8188EEIEEE80211::reorderTimerFired);
    if (!_reorderTimer) return false;
    rxwl->addEventSource(_reorderTimer);

    IOLog("rtl8188ee: RTL8188EEIEEE80211 initialized\n");
    return true;
}

void RTL8188EEIEEE80211::free()
{
    clearKeys();
    releaseSta();
    rxBaTeardownAll();
    if (_reorderTimer) {
        IOWorkLoop *rxwl = _parent ? _parent->getRxWorkLoop() : nullptr;
        if (rxwl) rxwl->removeEventSource(_reorderTimer);
        _reorderTimer->release();
        _reorderTimer = nullptr;
    }
    if (_rxBaLock) { IOLockFree(_rxBaLock); _rxBaLock = nullptr; }
    _manualScanAbort = true;
    if (_manualScanTC) { thread_call_cancel(_manualScanTC); thread_call_free(_manualScanTC); _manualScanTC = nullptr; }
    if (_connectTC) { thread_call_cancel(_connectTC); thread_call_free(_connectTC); _connectTC = nullptr; }
    if (_timer)  { _wl->removeEventSource(_timer); _timer->release();  _timer = nullptr; }
    if (_gate)   { _wl->removeEventSource(_gate);  _gate->release();   _gate = nullptr; }
    if (_wl)     { _wl->release();   _wl = nullptr; }
    if (_lock)   { IOLockFree(_lock);    _lock = nullptr; }
    if (_bssLock){ IOLockFree(_bssLock); _bssLock = nullptr; }

    /* Free BSS list */
    RTL8188EEBSS *b = _bssList;
    while (b) {
        RTL8188EEBSS *n = b->next;
        IOFree(b, sizeof(*b));
        b = n;
    }
    _bssList = nullptr;
    super::free();
}

void RTL8188EEIEEE80211::clearKeys()
{
    if (_powered && _hw && _hw->ops && _hw->ops->set_key) {
        if (_ptkConf)
            _hw->ops->set_key(_hw, DISABLE_KEY, _vif, _sta, _ptkConf);
        if (_gtkConf)
            _hw->ops->set_key(_hw, DISABLE_KEY, _vif, nullptr, _gtkConf);
    }

    if (_ptkConf) {
        IOFree(_ptkConf, sizeof(*_ptkConf));
        _ptkConf = nullptr;
    }
    if (_gtkConf) {
        IOFree(_gtkConf, sizeof(*_gtkConf));
        _gtkConf = nullptr;
    }
    memset(_ptk, 0, sizeof(_ptk));
    memset(_gtk, 0, sizeof(_gtk));
    memset(_ccmpTxPn, 0, sizeof(_ccmpTxPn));
    _rxCcmpIvSkipLogged = false;
}

void RTL8188EEIEEE80211::releaseSta()
{
    if (!_sta)
        return;

    if (_hw && _hw->ops && _hw->ops->sta_remove && _vif)
        _hw->ops->sta_remove(_hw, _vif, _sta);

    IOFree(_sta, _staAllocSize ? _staAllocSize : sizeof(struct ieee80211_sta));
    _sta = nullptr;
    _staAllocSize = 0;
    rtlwifi_clear_sta();
    _txBaActive = false;
    _dataSeq = 0;
    rxBaTeardownAll();
}

static const char *rtl8188eeCipherName(uint32_t cipher)
{
    switch (cipher) {
    case WLAN_CIPHER_SUITE_CCMP:
        return "CCMP";
    case WLAN_CIPHER_SUITE_TKIP:
        return "TKIP";
    default:
        return "unknown";
    }
}

bool RTL8188EEIEEE80211::installKey(struct ieee80211_key_conf **slot, bool pairwise,
                                uint8_t keyidx, uint32_t cipher,
                                const uint8_t *tk, uint8_t tk_len)
{
    if (!_hw || !_hw->ops || !_hw->ops->set_key || !slot || !tk || tk_len == 0 || tk_len > 32)
        return false;
    if (cipher != WLAN_CIPHER_SUITE_CCMP && cipher != WLAN_CIPHER_SUITE_TKIP)
        return false;
    if (cipher == WLAN_CIPHER_SUITE_CCMP && tk_len != 16)
        return false;
    if (cipher == WLAN_CIPHER_SUITE_TKIP && tk_len != 32)
        return false;

    if (*slot) {
        _hw->ops->set_key(_hw, DISABLE_KEY, _vif, pairwise ? _sta : nullptr, *slot);
        IOFree(*slot, sizeof(**slot));
        *slot = nullptr;
    }

    struct ieee80211_key_conf *key =
        (struct ieee80211_key_conf *)IOMallocZero(sizeof(*key));
    if (!key)
        return false;

    key->cipher = cipher;
    key->keyidx = (s8)keyidx;
    key->flags = pairwise ? IEEE80211_KEY_FLAG_PAIRWISE : 0;
    key->keylen = tk_len;
    key->iv_len = 8;
    key->icv_len = (cipher == WLAN_CIPHER_SUITE_TKIP) ? 4 : 8;
    memcpy(key->key, tk, tk_len);

    int ret = _hw->ops->set_key(_hw, SET_KEY, _vif, pairwise ? _sta : nullptr, key);
    if (ret) {
        IOLog("rtl8188ee: failed to install %s %s key ret=%d\n",
              pairwise ? "pairwise" : "group", rtl8188eeCipherName(cipher), ret);
        IOFree(key, sizeof(*key));
        return false;
    }

    *slot = key;
    if (pairwise)
        memset(_ccmpTxPn, 0, sizeof(_ccmpTxPn));
    IOLog("rtl8188ee: installed %s %s key idx=%u hw_idx=%u\n",
          pairwise ? "pairwise" : "group", rtl8188eeCipherName(cipher),
          keyidx, key->hw_key_idx);
    return true;
}

/* ------------------------------------------------------------------ */
/*  start / stop                                                        */
/* ------------------------------------------------------------------ */

/* rtlwifi_mark_interface_started() -- sets RTL_STATUS_INTERFACE_START
 * (real rtlwifi's own status bit) so that real rtl_op_start() actually
 * reaches intf_ops->adapter_start() -> enable_interrupt(), instead of
 * silently no-op'ing on its own status-bit guard. See the full trace
 * in the call site inside start() below, and in rtlwifi_compat.h.
 * extern "C" here (at file scope, matching rtlwifi_do_interrupt()'s
 * declaration further down this file) is required: rtlwifi_compat.h
 * has no extern "C" wrapping of its own, so a C++ translation unit
 * needs its own linkage-correct redeclaration to call a symbol
 * defined in the .c-compiled compat layer. This must be declared here
 * at file scope, NOT inside start() -- extern "C" is a linkage
 * specification and is not legal at block/function scope in that
 * form (confirmed: an earlier version of this fix tried exactly that
 * and failed with "expected unqualified-id"). */
extern "C" void rtlwifi_mark_interface_started(void);

IOReturn RTL8188EEIEEE80211::start()
{
    RTL8188EE_STAGE("IEEE80211::start entered");

    /* RTL8188EE is a single-chip target — no lookup table, just confirm
     * the PCI device ID matches and use rtl88ee_hal_cfg directly. */
    if (_pcidev->device != RTL8188EE_PCI_DEVICE_ID) {
        IOLog("rtl8188ee: unexpected PCI device %04x (expected %04x) — cannot probe\n",
              _pcidev->device, RTL8188EE_PCI_DEVICE_ID);
        return kIOReturnUnsupported;
    }
    const struct rtl_hal_cfg *chip = &rtl88ee_hal_cfg;
    RTL8188EE_STAGE("chip matched: device=%04x", _pcidev->device);

    const struct pci_device_id fake_id = {
        .vendor      = _pcidev->vendor,
        .device      = _pcidev->device,
        .subvendor   = PCI_ANY_ID,
        .subdevice   = PCI_ANY_ID,
        .driver_data = (unsigned long)chip,
    };

    RTL8188EE_STAGE("calling rtl_pci_probe");
    int ret = rtl_pci_probe(_pcidev, &fake_id);
    RTL8188EE_STAGE("rtl_pci_probe returned %d", ret);
    if (ret != 0) {
        IOLog("rtl8188ee: rtl_pci_probe failed: %d\n", ret);
        return kIOReturnError;
    }

    /* Use the hw pointer that ieee80211_alloc_hw() registered in the compat
     * layer via rtl8188ee_register_hw().  rtl8188ee_get_hw() is the external-linkage
     * accessor for the static g_rtl8188ee_hw variable — avoids both the fragile
     * *(ieee80211_hw **)rtwdev double-dereference and the UB of declaring
     * 'extern' on a static variable from another TU. */
    _hw = rtlwifi_get_hw();

    /* CONFIRMED real gap (2026-08-25, findings.md Section 96 follow-up):
     * real rtl_pci_probe() (pci.c:2234) ends with
     * set_bit(RTL_STATUS_INTERFACE_START, &rtlpriv->status) right before
     * returning success -- this port's compat build of rtl_pci_probe()
     * either doesn't reach that exact tail (a goto fail* path, or the
     * final stretch just isn't exercised the same way under this
     * port's compat shims) or the bit lives in a status word this
     * compat layer doesn't wire up. Without it, real rtl_op_start()
     * (core.c:118, called below via _hw->ops->start()) silently
     * returns 0 on its `!test_bit(RTL_STATUS_INTERFACE_START, ...)`
     * guard -- success, but never reaching intf_ops->adapter_start()
     * (rtl_pci_start(), pci.c:1697), which is the ONLY real call site
     * of cfg->ops->enable_interrupt(hw) in this whole driver. Net
     * effect confirmed on hardware: irq_enabled stayed 0 forever, so
     * rtlwifi_do_interrupt() (rtlwifi_compat.c) silently no-op'd on
     * every single real PCI interrupt -- zero RX ever reached the
     * driver, with no error anywhere in the chain.
     *
     * FIRST ATTEMPT at this fix tried to set the bit directly here via
     * `probe_priv->status` -- does NOT compile: struct rtl_priv is only
     * forward-declared in RTL8188EEIEEE80211.hpp (`struct rtl_priv;`), this
     * .cpp never #includes the real wifi.h that defines its full layout
     * (unlike rtlwifi_compat.c, which does). Every other place this
     * kext needs to touch real rtlwifi internals goes through a small
     * exported compat function instead (see rtlwifi_do_interrupt() for
     * the established pattern) -- this follows the same approach. */
    /* rtlwifi_mark_interface_started() -- see declaration comment above
     * RTL8188EEIEEE80211::start() and in rtlwifi_compat.h for the full trace
     * of why this call exists. */
    if (_hw)
        rtlwifi_mark_interface_started();

    /* rtwdev is hw->priv (allocated contiguously after ieee80211_hw in alloc_hw).
     * Note: rtl_pci_probe stores hw (not rtwdev) in pdev->driver_data via pci_set_drvdata(). */
    if (_hw) {
        _rtwdev = (struct rtl_priv *)_hw->priv;
    } else {
        _rtwdev = nullptr;
    }

    RTL8188EE_STAGE("rtwdev=%p hw=%p", (void *)_rtwdev, (void *)_hw);

    /* Read MAC address — SET_IEEE80211_PERM_ADDR() copies EFuse MAC into
     * hw->wiphy->perm_addr during rtw_register_hw(); read it from there. */
    if (_hw && _hw->wiphy) {
        memcpy(_macAddr, _hw->wiphy->perm_addr, 6);
        IOLog("rtl8188ee: MAC address: %02x:%02x:%02x:%02x:%02x:%02x\n",
              _macAddr[0], _macAddr[1], _macAddr[2],
              _macAddr[3], _macAddr[4], _macAddr[5]);
    }

    /* Create virtual interface in the driver.
     * NOTE: _rtwdev must NOT be reassigned here. It has been correctly set from
     * _hw->priv above. */
    if (_hw) {
        RTL8188EE_STAGE("adding STA interface");
        _vif = (struct ieee80211_vif *)IOMallocZero(
            sizeof(struct ieee80211_vif) + 128);
    /* Register with the C-side single-station bridge as soon as _vif
     * exists, so ieee80211_find_sta() can already validate against it
     * even before a station is associated (sta starts NULL). */
    rtlwifi_set_vif_sta(_vif, nullptr);
        if (_vif) {
            _vif->type = NL80211_IFTYPE_STATION;
            memcpy(_vif->addr, _macAddr, 6);
            /* bss_conf.bssid must never be NULL — iterators dereference it
             * for every RX frame even before association. */
            _vif->bss_conf.bssid = _vif->bss_conf.bssid_buf;
            if (_hw->ops && _hw->ops->add_interface)
                _hw->ops->add_interface(_hw, _vif);
            rtlwifi_register_vif(_vif);
        }
        RTL8188EE_STAGE("add_interface done");

        RTL8188EE_STAGE("calling hw->ops->start");
        if (_hw->ops && _hw->ops->start) {
            int startRet = _hw->ops->start(_hw);
            RTL8188EE_STAGE("hw->ops->start returned %d", startRet);
            if (startRet != 0) {
                IOLog("rtl8188ee: hw->ops->start failed: %d\n", startRet);
            } else {
                _powered = true;
                /* TEMPORARY DIAGNOSTIC (2026-08-26) -- see
                 * rtlwifi_log_rcr_state() in rtlwifi_compat.c/.h for the
                 * full findings.md Section 97 follow-up rationale.
                 * Strip once RCR is confirmed correct or the real bug
                 * is found here. */
                rtlwifi_log_rcr_state();
                /* TEMPORARY DIAGNOSTIC (2026-08-26) -- see
                 * rtlwifi_log_iqk_lc_state() in rtlwifi_compat.c/.h for
                 * the full findings.md Section 98 follow-up rationale.
                 * Next suspect after RCR was ruled out. Strip once
                 * IQK/LC is confirmed correct or the real bug is found
                 * here. */
                rtlwifi_log_iqk_lc_state();
            }
        }
    }

    _state = RTL8188EE_STATE_IDLE;
    _scanReturnState = RTL8188EE_STATE_IDLE;
    RTL8188EE_STAGE("IEEE80211::start complete — SUCCESS");
    return kIOReturnSuccess;
}

void RTL8188EEIEEE80211::stop()
{
    IOLog("rtl8188ee: IEEE80211 stop\n");
    _timer->cancelTimeout();

    if ((_state == RTL8188EE_STATE_CONNECTED ||
         (_state == RTL8188EE_STATE_SCANNING &&
          _scanReturnState == RTL8188EE_STATE_CONNECTED)) && _powered)
        doDisconnect();
    else {
        clearKeys();
        releaseSta();
    }

    if (_vif && _hw && _hw->ops) {
        if (_powered && _hw->ops->stop) {
            _hw->ops->stop(_hw, false);
            _powered = false;
        }
        rtlwifi_unregister_vif();
        if (_hw->ops->remove_interface) {
            _hw->ops->remove_interface(_hw, _vif);
        }
        IOFree(_vif, sizeof(*_vif) + 128);
        _vif = nullptr;
    }

    if (_pcidev) rtl_pci_disconnect(_pcidev);
    _rtwdev = nullptr;
    _hw     = nullptr;
    _state  = RTL8188EE_STATE_IDLE;
    _scanReturnState = RTL8188EE_STATE_IDLE;
}

/* ------------------------------------------------------------------ */
/*  Power on/off (called from enable/disable)                          */
/* ------------------------------------------------------------------ */

IOReturn RTL8188EEIEEE80211::powerOn()
{
    IOLog("rtl8188ee: IEEE80211 powerOn\n");
    if (_powered) return kIOReturnSuccess;
    if (!_hw || !_hw->ops || !_hw->ops->start) return kIOReturnNotReady;
    int ret = _hw->ops->start(_hw);
    if (ret) {
        IOLog("rtl8188ee: hw->ops->start failed: %d\n", ret);
        return kIOReturnError;
    }
    _powered = true;
    return kIOReturnSuccess;
}

void RTL8188EEIEEE80211::powerOff()
{
    IOLog("rtl8188ee: IEEE80211 powerOff\n");
    if (!_powered) return;
    if (_hw && _hw->ops && _hw->ops->stop)
        _hw->ops->stop(_hw, false);
    _powered = false;
}

/* ------------------------------------------------------------------ */
/*  Interrupt dispatch                                                  */
/* ------------------------------------------------------------------ */

/* rtlwifi_do_interrupt() -- real ISR body (findings.md Section 96.6),
 See the declaration comment in rtlwifi_compat.h for why the old stub must
 * not be reintroduced alongside this. */
extern "C" bool rtlwifi_do_interrupt(void);

void RTL8188EEIEEE80211::handleInterrupt()
{
    rtlwifi_do_interrupt();
}

/* ------------------------------------------------------------------ */
/*  TX path: Ethernet → 802.11 data frame                              */
/* ------------------------------------------------------------------ */

UInt32 RTL8188EEIEEE80211::outputPacket(mbuf_t m)
{
    /* Need an associated STA before data frames can be sent. */
    bool connected = (_state == RTL8188EE_STATE_CONNECTED) ||
                     (_state == RTL8188EE_STATE_SCANNING &&
                      _scanReturnState == RTL8188EE_STATE_CONNECTED &&
                      (_manualScanChannelCount == 0 ||
                       _manualScanOnHomeChannel));
    if (!connected || !_rtwdev || !_hw || !_vif || !_sta) {
        mbuf_freem(m);
        return kIOReturnOutputDropped;
    }

    /* txDataFrame() encapsulates the Ethernet frame as an 802.11 data frame
     * and consumes (frees) the mbuf in all paths. */
    return txDataFrame(m) ? kIOReturnOutputSuccess : kIOReturnOutputDropped;
}

/* ------------------------------------------------------------------ */
/*  RX path: sk_buff from driver → mbuf to macOS                       */
/* ------------------------------------------------------------------ */

void RTL8188EEIEEE80211::rxFrame(struct sk_buff *skb)
{
    if (!skb) return;

    struct ieee80211_rx_status *rxs = IEEE80211_SKB_RXCB(skb);
    _rssi = rxs->signal;

    struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
    __le16 fc = hdr->frame_control;

    _rxFrameCount++;

    /* findings.md Section 104: temporary raw diagnostic -- Section 103
     * found rxFrameCount=12 but rxScanRelevantCount=0 during a scan
     * (frames arrive, none recognized as beacon/probe-resp). Every
     * code-level check (ieee80211_is_mgmt/is_data masks, STYPE
     * constants, le16_to_cpu, struct layout) read correct against real
     * Linux kernel source and this port's own x86_64/little-endian
     * assumptions -- so instead of continuing to audit in the
     * abstract, log the raw frame_control + derived type/stype +
     * skb->len for every RX'd frame, to see directly what's actually
     * arriving rather than guessing further. Rate-limited to the
     * first 20 frames per scan (via _rxFrameCount, reset at scan
     * start) to avoid flooding the ring buffer the way the interrupt-
     * loop diagnostic did in Section 98. */
    if (_state == RTL8188EE_STATE_SCANNING && _rxFrameCount <= 20) {
        uint16_t raw_fc = le16_to_cpu(fc);
        IOLog("rtl8188ee: [rxdiag] frame #%u fc=0x%04x type=0x%x stype=0x%x "
              "len=%u ismgmt=%d isdata=%d\n",
              _rxFrameCount, raw_fc, raw_fc & 0x000c, raw_fc & 0x00f0,
              skb->len, ieee80211_is_mgmt(fc), ieee80211_is_data(fc));
    }

    /* TEMPORARY DIAGNOSTIC: `connect` times out on real hardware with no
     * visibility into whether anything arrives after the auth frame is
     * sent -- the [rxdiag] log above only fires during SCANNING. Log
     * unconditionally (no 20-frame cap; the auth/assoc window is short
     * and bounded by the 3s per-attempt timeout, so this can't flood the
     * ring buffer the way the interrupt-loop diagnostic did in Section
     * 98) whenever we're actually waiting on a response. Strip once the
     * connect timeout root cause is found, per this project's standing
     * rule about not leaving permanent unconditional log spam. */
    if (_state == RTL8188EE_STATE_AUTHENTICATING ||
        _state == RTL8188EE_STATE_ASSOCIATING) {
        uint16_t raw_fc = le16_to_cpu(fc);
        struct ieee80211_hdr_3addr *h3 = (struct ieee80211_hdr_3addr *)skb->data;
        bool have_addrs = skb->len >= sizeof(*h3);
        _rxAuthFrameCount++;
        IOLog("rtl8188ee: [authrxdiag] frame #%u fc=0x%04x type=0x%x stype=0x%x "
              "len=%u ismgmt=%d isdata=%d addr1=%02x:%02x:%02x:%02x:%02x:%02x "
              "addr2=%02x:%02x:%02x:%02x:%02x:%02x addr3=%02x:%02x:%02x:%02x:%02x:%02x\n",
              _rxAuthFrameCount, raw_fc, raw_fc & 0x000c, raw_fc & 0x00f0,
              skb->len, ieee80211_is_mgmt(fc), ieee80211_is_data(fc),
              have_addrs ? h3->addr1[0] : 0, have_addrs ? h3->addr1[1] : 0,
              have_addrs ? h3->addr1[2] : 0, have_addrs ? h3->addr1[3] : 0,
              have_addrs ? h3->addr1[4] : 0, have_addrs ? h3->addr1[5] : 0,
              have_addrs ? h3->addr2[0] : 0, have_addrs ? h3->addr2[1] : 0,
              have_addrs ? h3->addr2[2] : 0, have_addrs ? h3->addr2[3] : 0,
              have_addrs ? h3->addr2[4] : 0, have_addrs ? h3->addr2[5] : 0,
              have_addrs ? h3->addr3[0] : 0, have_addrs ? h3->addr3[1] : 0,
              have_addrs ? h3->addr3[2] : 0, have_addrs ? h3->addr3[3] : 0,
              have_addrs ? h3->addr3[4] : 0, have_addrs ? h3->addr3[5] : 0);
    }

    if (ieee80211_is_mgmt(fc)) {
        processRxMgmt(skb);
    } else if (ieee80211_is_data(fc)) {
        processRxData(skb);
    } else {
        kfree_skb(skb);
    }
}

void RTL8188EEIEEE80211::processRxMgmt(struct sk_buff *skb)
{
    struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
    __le16 fc = hdr->frame_control;
    uint16_t stype = le16_to_cpu(fc) & 0x00f0;

    switch (stype) {
    case 0x0080: /* beacon */
    case 0x0050: /* probe response */
        if (_state == RTL8188EE_STATE_SCANNING) {
            _rxScanRelevantCount++;
            processScanResult(skb);
        } else if (_state == RTL8188EE_STATE_CONNECTED) {
            /* findings.md Section 109.7-109.8: feed real upstream's own
             * link-liveness counter. rtl_beacon_statistic() internally
             * verifies link_state/opmode/frame-type/length/BSSID match
             * against rtlpriv->mac80211.bssid before incrementing
             * anything, so this is safe to call unconditionally here --
             * it silently no-ops for beacons from other nearby APs.
             * Without this, rtl_watchdog_wq_callback()'s "AP off, try to
             * reconnect now" 10s liveness check false-positives on every
             * connection regardless of real traffic (this port also
             * never reaches the num_rx_inperiod++ in real pci.c's RX
             * interrupt handler, the watchdog's other input -- see the
             * rtl_beacon_statistic() declaration in rtlwifi_compat.h for
             * the full trail). Does not consume/free skb. */
            rtl_beacon_statistic(_hw, skb);
            kfree_skb(skb);
        } else
            kfree_skb(skb);
        break;

    case 0x00B0: /* auth */
        if (_state == RTL8188EE_STATE_AUTHENTICATING) {
            /* Only accept an auth response actually sent by our target AP.
             * Without this we'd treat any stray/stale auth frame as success,
             * falsely "associating" while the AP never admitted us. */
            struct ieee80211_hdr_3addr *h3 =
                (struct ieee80211_hdr_3addr *)skb->data;
            if (memcmp(h3->addr3, _targetBSS.bssid, 6) != 0) {
                IOLog("rtl8188ee: auth resp from %02x:%02x:%02x:%02x:%02x:%02x "
                      "!= target BSSID — ignoring\n",
                      h3->addr3[0], h3->addr3[1], h3->addr3[2],
                      h3->addr3[3], h3->addr3[4], h3->addr3[5]);
                kfree_skb(skb);
                break;
            }
            uint8_t *body = skb->data + sizeof(struct ieee80211_hdr_3addr);
            uint32_t body_len = skb->len - sizeof(struct ieee80211_hdr_3addr);
            /* auth body: algo(2), seq(2), status(2) */
            if (body_len >= 6) {
                uint16_t status = (uint16_t)(body[4] | (body[5] << 8));
                if (status == 0) {
                    IOLog("rtl8188ee: auth success, sending assoc\n");
                    doAssociate();
                } else {
                    IOLog("rtl8188ee: auth failed status=%u, retrying\n", status);
                    _state = RTL8188EE_STATE_IDLE;
                }
            } else {
                doAssociate(); /* assume success */
            }
        }
        kfree_skb(skb);
        break;

    case 0x0010: /* assoc response */
        if (_state == RTL8188EE_STATE_ASSOCIATING)
            processAssocResponse(skb);
        else
            kfree_skb(skb);
        break;

    case 0x0030: /* reassoc response */
        if (_state == RTL8188EE_STATE_ASSOCIATING)
            processAssocResponse(skb);
        else
            kfree_skb(skb);
        break;

    case 0x00A0: /* disassoc */
    case 0x00C0: /* deauth */
        if (_state == RTL8188EE_STATE_CONNECTED ||
            _state == RTL8188EE_STATE_HANDSHAKING ||
            (_state == RTL8188EE_STATE_SCANNING &&
             _scanReturnState == RTL8188EE_STATE_CONNECTED)) {
            struct ieee80211_hdr_3addr *h3 =
                (struct ieee80211_hdr_3addr *)skb->data;
            bool fromTarget = memcmp(h3->addr3, _targetBSS.bssid, 6) == 0 ||
                              memcmp(h3->addr2, _targetBSS.bssid, 6) == 0;
            bool addressedToUs = memcmp(h3->addr1, _macAddr, 6) == 0 ||
                                 is_broadcast_ether_addr(h3->addr1);
            if (!fromTarget || !addressedToUs) {
                kfree_skb(skb);
                break;
            }
            /* Log which frame and the reason code — the AP's reason for
             * dropping us a few seconds after connect (e.g. excessive retries
             * vs. class-3 violation) is the key diagnostic. */
            {
                const uint8_t *rb = skb->data + sizeof(*h3);
                uint16_t reason = (skb->len >= sizeof(*h3) + 2) ?
                                  (uint16_t)(rb[0] | (rb[1] << 8)) : 0;
                IOLog("rtl8188ee: %s from AP, reason=%u — disconnecting\n",
                      (stype == 0x00C0) ? "deauth" : "disassoc", reason);
            }
            clearKeys();
            _txBaActive = false;
            rxBaTeardownAll();
            _state = RTL8188EE_STATE_IDLE;
            _scanReturnState = RTL8188EE_STATE_IDLE;
            if (_parent)
                _parent->setLinkStatus(kIONetworkLinkValid);
        }
        kfree_skb(skb);
        break;

    case 0x00D0: /* action */
        if (_state == RTL8188EE_STATE_CONNECTED) {
            struct ieee80211_hdr_3addr *h3 =
                (struct ieee80211_hdr_3addr *)skb->data;
            const uint8_t *b = skb->data + sizeof(*h3);
            uint32_t blen = (skb->len > sizeof(*h3)) ?
                            skb->len - (uint32_t)sizeof(*h3) : 0;
            /* BlockAck (ADDBA/DELBA) action frames from our AP only. */
            if (blen >= 2 && b[0] == WLAN_CATEGORY_BACK &&
                memcmp(h3->addr3, _targetBSS.bssid, 6) == 0)
                handleBackAction(b, blen);
        }
        kfree_skb(skb);
        break;

    default:
        kfree_skb(skb);
        break;
    }
}

static uint32_t rtl8188eeReadSuite(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void rtl8188eeWriteSuite(uint8_t *p, uint32_t suite)
{
    p[0] = (uint8_t)(suite >> 24);
    p[1] = (uint8_t)(suite >> 16);
    p[2] = (uint8_t)(suite >> 8);
    p[3] = (uint8_t)suite;
}

static bool rtl8188eeRsnSelectCcmpPsk(const uint8_t *rsn, uint8_t len,
                                  uint32_t *pairwise_cipher,
                                  uint32_t *group_cipher)
{
    const uint8_t *p = rsn;
    const uint8_t *end = rsn + len;

    if (p + 8 > end)
        return false;

    p += 2; /* version */
    uint32_t group = rtl8188eeReadSuite(p);
    p += 4;

    if (p + 2 > end)
        return false;
    uint16_t pairwiseCount = (uint16_t)(p[0] | (p[1] << 8));
    p += 2;
    if (p + pairwiseCount * 4 > end)
        return false;

    bool hasCcmp = false;
    for (uint16_t i = 0; i < pairwiseCount; i++, p += 4) {
        if (rtl8188eeReadSuite(p) == WLAN_CIPHER_SUITE_CCMP)
            hasCcmp = true;
    }

    if (p + 2 > end)
        return false;
    uint16_t akmCount = (uint16_t)(p[0] | (p[1] << 8));
    p += 2;
    if (p + akmCount * 4 > end)
        return false;

    bool hasPsk = false;
    for (uint16_t i = 0; i < akmCount; i++, p += 4) {
        if (rtl8188eeReadSuite(p) == 0x000FAC02) /* 00-0f-ac:2 PSK */
            hasPsk = true;
    }

    if (!hasCcmp || !hasPsk)
        return false;

    if (group != WLAN_CIPHER_SUITE_CCMP &&
        group != WLAN_CIPHER_SUITE_TKIP)
        group = WLAN_CIPHER_SUITE_CCMP;

    if (pairwise_cipher)
        *pairwise_cipher = WLAN_CIPHER_SUITE_CCMP;
    if (group_cipher)
        *group_cipher = group;
    return true;
}

static uint16_t rtl8188eeBuildSelectedRsnIe(uint8_t *out, uint32_t group_cipher)
{
    if (group_cipher != WLAN_CIPHER_SUITE_TKIP)
        group_cipher = WLAN_CIPHER_SUITE_CCMP;

    uint8_t *p = out;
    *p++ = WLAN_EID_RSN;
    *p++ = 20;           /* body length */
    *p++ = 1; *p++ = 0;  /* version */
    rtl8188eeWriteSuite(p, group_cipher); p += 4;
    *p++ = 1; *p++ = 0;  /* one pairwise cipher */
    rtl8188eeWriteSuite(p, WLAN_CIPHER_SUITE_CCMP); p += 4;
    *p++ = 1; *p++ = 0;  /* one AKM */
    rtl8188eeWriteSuite(p, 0x000FAC02); p += 4; /* PSK */
    *p++ = 0; *p++ = 0;  /* RSN capabilities */
    return (uint16_t)(p - out);
}

void RTL8188EEIEEE80211::processScanResult(struct sk_buff *skb)
{
    if (!skb || skb->len < sizeof(struct ieee80211_hdr) + 12) {
        kfree_skb(skb);
        return;
    }

    /* Parse beacon/probe-resp minimal fields */
    const uint8_t *body = skb->data + sizeof(struct ieee80211_hdr_3addr);
    const uint8_t *end  = skb->data + skb->len;
    /* Skip: timestamp(8), beacon_int(2), capability(2) */
    body += 12;

    RTL8188EEBSS *bss = (RTL8188EEBSS *)IOMallocZero(sizeof(RTL8188EEBSS));
    if (!bss) { kfree_skb(skb); return; }

    /* BSSID is addr3 in a beacon from AP */
    struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
    memcpy(bss->bssid, hdr->addr3, 6);

    /* Walk IEs */
    while (body + 2 <= end) {
        uint8_t id = body[0];
        uint8_t len = body[1];
        if (body + 2 + len > end) break;

        if (id == WLAN_EID_SSID && len > 0 && len <= 32) {
            memcpy(bss->ssid, body + 2, len);
            bss->ssid_len = len;
        } else if (id == WLAN_EID_DS_PARAMS && len >= 1) {
            bss->channel = body[2];
        } else if (id == WLAN_EID_HT_OPERATION && len >= 1 && bss->channel == 0) {
            bss->channel = body[2];
        } else if (id == WLAN_EID_RSN) {
            uint32_t pairwise = 0;
            uint32_t group = 0;
            if (rtl8188eeRsnSelectCcmpPsk(body + 2, len, &pairwise, &group)) {
                bss->cipher = pairwise;
                bss->group_cipher = group;
                bss->akm = 0x000FAC02; /* PSK */
            }
        } else if (id == WLAN_EID_VENDOR_SPECIFIC &&
                   len >= 8 && body[2] == 0x00 && body[3] == 0x50 &&
                   body[4] == 0xf2 && body[5] == 0x01 &&
                   bss->cipher == 0) {
            /* Legacy WPA IE. Keep this as scan metadata only; association
             * still prefers RSN/WPA2 when the AP advertises it. */
            bss->cipher = WLAN_CIPHER_SUITE_TKIP;
            bss->group_cipher = WLAN_CIPHER_SUITE_TKIP;
            bss->akm    = 0x000FAC02; /* PSK */
        }

        /* Copy all IEs */
        uint16_t copy = (uint16_t)(2 + len);
        if (bss->ies_len + copy < sizeof(bss->ies)) {
            memcpy(bss->ies + bss->ies_len, body, copy);
            bss->ies_len += copy;
        }
        body += 2 + len;
    }

    struct ieee80211_rx_status *rxs = IEEE80211_SKB_RXCB(skb);
    bss->rssi = rxs->signal;
    bss->freq = rxs->freq;
    bss->last_seen_scan = _scanGeneration;
    
    if (bss->channel == 0 && bss->freq) {
        int f = bss->freq;
        if (f == 2484)
            bss->channel = 14;
        else if (f >= 2412 && f <= 2472)
            bss->channel = (f - 2407) / 5;
        else if (f >= 5000 && f <= 5900)
            bss->channel = (f - 5000) / 5;
    }

    /* Add to BSS list (deduplicate by BSSID) */
    IOLockLock(_bssLock);
    for (RTL8188EEBSS *e = _bssList; e; e = e->next) {
        if (memcmp(e->bssid, bss->bssid, 6) == 0) {
            /* Update existing */
            RTL8188EEBSS *saved_next = e->next;
            memcpy(e, bss, sizeof(*bss));
            e->next = saved_next; /* preserve linkage */
            IOFree(bss, sizeof(*bss));
            IOLockUnlock(_bssLock);
            kfree_skb(skb);
            return;
        }
    }
    bss->next = _bssList;
    _bssList  = bss;
    _bssCount++;
    IOLockUnlock(_bssLock);

    kfree_skb(skb);
}

void RTL8188EEIEEE80211::processRxData(struct sk_buff *skb)
{
    bool connected = (_state == RTL8188EE_STATE_CONNECTED) ||
                     (_state == RTL8188EE_STATE_HANDSHAKING) ||
                     (_state == RTL8188EE_STATE_SCANNING &&
                      _scanReturnState == RTL8188EE_STATE_CONNECTED);
    if (!connected) {
        kfree_skb(skb);
        return;
    }

    /* Mirrors the rtl_beacon_statistic() call in processRxMgmt() (findings.md
     * Section 109.7-109.8): feed real upstream's OTHER link-liveness input.
     * rtl_watchdog_wq_callback() (base.c) declares the AP dead after 10s of
     * (link_info.bcn_rx_inperiod + link_info.num_rx_inperiod) == 0.
     * num_rx_inperiod is only ever incremented in real rtlwifi's own PCI/USB
     * RX interrupt handlers (pci.c/usb.c), which this port never reaches --
     * RX is driven by this port's own IOKit interrupt path instead. Without
     * this, the watchdog's only working input is bcn_rx_inperiod, so any
     * burst that starves beacons specifically (not just data) for 10s still
     * forces a disconnect even though real data is flowing. Counting every
     * accepted data frame here closes that gap the same way real hardware's
     * RX-interrupt-driven count would.
     *
     * Does NOT touch rtlpriv->link_info directly here: struct rtl_priv is
     * only forward-declared in RTL8188EEIEEE80211.hpp (`struct rtl_priv;`),
     * this .cpp never #includes the real wifi.h that defines its full
     * layout (unlike rtlwifi_compat.c, which does) -- see the identical
     * note above RTL8188EEIEEE80211::start()'s rtlwifi_mark_interface_started()
     * call for the established pattern. Routed through a small exported
     * compat function instead, same as that call and rtl_beacon_statistic(). */
    if (_state == RTL8188EE_STATE_CONNECTED)
        rtlwifi_mark_rx_activity(_hw);

    /* If this TID has an active downlink BlockAck agreement, run the frame
     * through the per-TID reorder buffer so A-MPDU subframes (and frames
     * retransmitted in a later A-MPDU) reach the stack in order.  Delivering
     * out of order collapses TCP and trips CCMP replay drops — that is the RX
     * regression aggregation otherwise causes. */
    struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
    if (ieee80211_is_data_qos(hdr->frame_control)) {
        uint16_t hdrlen = ieee80211_get_hdrlen_from_skb(skb);
        if (skb->len >= hdrlen) {
            uint8_t tid = (uint8_t)(skb->data[hdrlen - 2] & 0x0f);
            if (tid < kRxBaNumTid && _rxBa[tid] && _rxBa[tid]->active) {
                uint16_t sn = (uint16_t)
                    ((le16_to_cpu(hdr->seq_ctrl) & 0xFFF0) >> 4);
                /* Section 119 instrumentation: added after a session
                 * where tx_byte_count/rx_byte_count both kept climbing
                 * (real 802.11-level TX/RX activity) while ping got
                 * 100% loss, and NEITHER [txstalldiag] (Section 117)
                 * nor [txdropdiag] (Section 118) fired -- ruling out
                 * every TX-side drop point instrumented so far. This
                 * BA reorder buffer (rxReorderInput() below) is the
                 * one RX-side place a frame can be silently withheld
                 * from deliverDataFrame() -- and therefore from
                 * [rxdatadiag] and the actual IP stack -- while still
                 * having been correctly received at the radio/
                 * descriptor level (counted in rxbytesunicast before
                 * this point). Logged once per second per TID rather
                 * than per-frame, since if this is the real bug it
                 * will fire continuously under a real stall and a
                 * per-frame log would flood the ring buffer. */
                static uint64_t s_last_ba_log_ticks[8] = {0};
                uint64_t now_ticks = mach_absolute_time();
                if (tid < 8 && (now_ticks - s_last_ba_log_ticks[tid]) > 1000000000ULL) {
                    IOLockLock(_rxBaLock);
                    RxReorder *r = _rxBa[tid];
                    uint32_t stored = (r && r->active) ? r->stored : 0;
                    uint16_t headSn = (r && r->active) ? r->headSn : 0;
                    IOLockUnlock(_rxBaLock);
                    IOLog("rtl8188ee: [rxbadiag] tid=%u sn=%u headSn=%u "
                          "stored=%u\n", tid, sn, headSn, stored);
                    s_last_ba_log_ticks[tid] = now_ticks;
                }
                rxReorderInput(tid, skb, sn);   /* takes ownership of skb */
                return;
            }
        }
    }

    deliverDataFrame(skb);   /* no active RX BA — deliver immediately */
}

/* Strip the 802.11 header (+ optional CCMP IV), de-aggregate A-MSDU if present,
 * and hand each MSDU to the network stack as Ethernet.  Takes ownership of skb. */
void RTL8188EEIEEE80211::deliverDataFrame(struct sk_buff *skb)
{
    struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)skb->data;
    uint16_t hdrlen = ieee80211_get_hdrlen_from_skb(skb);
    if (skb->len < hdrlen) { kfree_skb(skb); return; }

    /* TEMPORARY DIAGNOSTIC: "connected but no data flows" investigation
     * (net-not-working session, post-110). Companion to [txdatadiag] --
     * this is the single choke point every inbound data frame passes
     * through (QoS-reordered or immediate). Logs unconditionally; real
     * data-plane RX volume during a ping test is low enough this can't
     * flood the ring buffer. Strip once root cause found. */
    if (kVerboseDiag) {
        bool prot = ieee80211_has_protected(hdr->frame_control);
        uint16_t rawfc = le16_to_cpu(hdr->frame_control);
        IOLog("rtl8188ee: [rxdatadiag] fc=0x%04x protected=%d hdrlen=%u len=%u "
              "addr1=%02x:%02x:%02x:%02x:%02x:%02x "
              "addr2=%02x:%02x:%02x:%02x:%02x:%02x\n",
              rawfc, prot, hdrlen, skb->len,
              hdr->addr1[0], hdr->addr1[1], hdr->addr1[2],
              hdr->addr1[3], hdr->addr1[4], hdr->addr1[5],
              hdr->addr2[0], hdr->addr2[1], hdr->addr2[2],
              hdr->addr2[3], hdr->addr2[4], hdr->addr2[5]);
    }

    bool amsdu = false;
    if (ieee80211_is_data_qos(hdr->frame_control))
        amsdu = (skb->data[hdrlen - 2] & 0x80) != 0;  /* QoS-ctl A-MSDU bit */

    if (amsdu) {
        /* QoS A-MSDU: header [+ CCMP IV] then a chain of subframes.  rtl8188ee
         * leaves the CCMP IV in the frame (mac80211 would normally strip it). */
        uint32_t off = hdrlen;
        if (ieee80211_has_protected(hdr->frame_control)) {
            if (skb->len < off + 8) { kfree_skb(skb); return; }
            off += 8;
        }
        deAmsdu(skb->data + off, skb->len - off);
        kfree_skb(skb);
        return;
    }

    /* Single MSDU.  Decrypted CCMP frames may still carry the 8-byte CCMP
     * header before the plaintext LLC/SNAP bytes. */
    uint32_t payload_off = hdrlen;
    if (skb->len < payload_off + 8) { kfree_skb(skb); return; }
    const uint8_t *llc = skb->data + payload_off;
    if ((llc[0] != 0xAA || llc[1] != 0xAA || llc[2] != 0x03) &&
        ieee80211_has_protected(hdr->frame_control) &&
        skb->len >= payload_off + 8 + 8) {
        const uint8_t *ccmp_llc = skb->data + payload_off + 8;
        if (ccmp_llc[0] == 0xAA && ccmp_llc[1] == 0xAA && ccmp_llc[2] == 0x03) {
            payload_off += 8;
            llc = ccmp_llc;
            if (!_rxCcmpIvSkipLogged) {
                IOLog("rtl8188ee: rx protected data includes CCMP IV, skipping it\n");
                _rxCcmpIvSkipLogged = true;
            }
        }
    }

    /* LLC SNAP: AA AA 03 00 00 00 ETHERTYPE */
    uint16_t ethertype = 0;
    if (llc[0] == 0xAA && llc[1] == 0xAA && llc[2] == 0x03) {
        ethertype = (uint16_t)((llc[6] << 8) | llc[7]);
        /* EAPOL is consumed by the MLME both during the handshake and once
         * connected: the AP may retransmit M3 if it never received our M4
         * (see handleEAPOL()). Never aggregated. */
        if (ethertype == ETH_P_PAE &&
            (_state == RTL8188EE_STATE_HANDSHAKING ||
             _state == RTL8188EE_STATE_CONNECTED)) {
            handleEAPOL(llc + 8, skb->len - payload_off - 8);
            kfree_skb(skb);
            return;
        }
    }

    /* Section 121 instrumentation: if neither the plain nor the
     * CCMP-IV-skip branch above found a valid LLC/SNAP header,
     * ethertype stays 0 and deliverEthernet() below still runs
     * unconditionally -- delivering whatever raw bytes llc[] actually
     * points at (quite possibly still-undecrypted CCMP IV, if the
     * skip-detection heuristic above didn't match) tagged as
     * ethertype 0. The OS networking stack would very plausibly just
     * silently discard an unrecognized ethertype, with nothing logged
     * anywhere in this driver -- a second, independent way real bytes
     * can be counted (skb->len, before this point) without ever
     * reaching the application. Logged once/sec since a real,
     * sustained-load failure would hit this repeatedly if it's the
     * cause. */
    if (ethertype == 0) {
        static uint64_t s_last_ethertype0_log_ticks = 0;
        uint64_t now_ticks = mach_absolute_time();
        if ((now_ticks - s_last_ethertype0_log_ticks) > 1000000000ULL) {
            IOLog("rtl8188ee: [ethertype0diag] protected=%d llc0=%02x llc1=%02x "
                  "llc2=%02x skblen=%u payload_off=%u\n",
                  (int)ieee80211_has_protected(hdr->frame_control),
                  llc[0], llc[1], llc[2], skb->len, payload_off);
            s_last_ethertype0_log_ticks = now_ticks;
        }
    }

    /* DA = addr1 (recipient = us), SA = addr3 (original source via DS) */
    uint32_t paylen = skb->len - payload_off - 8; /* strip 802.11/CCMP/LLC */
    deliverEthernet(hdr->addr1, hdr->addr3, ethertype, llc + 8, paylen);
    kfree_skb(skb);
}

/* Build one Ethernet frame [da][sa][ethertype][payload] and inject it. */
void RTL8188EEIEEE80211::deliverEthernet(const uint8_t *da, const uint8_t *sa,
                                     uint16_t ethertype,
                                     const uint8_t *payload, uint32_t paylen)
{
    /* Allocate via IONetworkController::allocatePacket (through the parent) —
     * NOT mbuf_allocpacket.  allocatePacket sets m_len/pkthdr.len consistently
     * for every segment, which the dlil input validator requires.
     * mbuf_copyback fills the data and is chain-safe. */
    if (!_parent) return;
    mbuf_t m = _parent->allocateInputPacket(14 + paylen);
    if (!m) return;

    uint8_t ehdr[14];
    memcpy(ehdr,     da, 6);
    memcpy(ehdr + 6, sa, 6);
    ehdr[12] = (uint8_t)(ethertype >> 8);
    ehdr[13] = (uint8_t)(ethertype & 0xff);

    if (mbuf_copyback(m, 0, 14, ehdr, MBUF_WAITOK) != 0 ||
        (paylen && mbuf_copyback(m, 14, paylen, payload, MBUF_WAITOK) != 0)) {
        mbuf_freem(m);
        return;
    }
    _parent->injectRxFrame(m);
}

/* Split an A-MSDU payload into its constituent MSDUs and deliver each. */
void RTL8188EEIEEE80211::deAmsdu(const uint8_t *data, uint32_t len)
{
    uint32_t pos = 0;
    uint32_t delivered = 0;
    /* Subframe: DA(6) SA(6) Length(2, big-endian) | MSDU(Length) | pad to a
     * 4-byte boundary (the last subframe is not padded). */
    while (pos + 14 <= len) {
        const uint8_t *sf = data + pos;
        uint16_t sublen = (uint16_t)((sf[12] << 8) | sf[13]);
        if (sublen < 8 || pos + 14 + sublen > len)
            break;   /* truncated / malformed */
        const uint8_t *msdu = sf + 14;
        if (msdu[0] == 0xAA && msdu[1] == 0xAA && msdu[2] == 0x03) {
            uint16_t ethertype = (uint16_t)((msdu[6] << 8) | msdu[7]);
            deliverEthernet(sf, sf + 6, ethertype, msdu + 8, sublen - 8);
            delivered++;
        }
        pos += (14u + sublen + 3u) & ~3u;   /* next subframe (4-byte aligned) */
    }
    /* Section 121 instrumentation: added after a session where
     * rx_byte_count kept climbing by megabytes (real 802.11-level RX,
     * counted before delivery) while ping got 100% loss and
     * [rxdatadiag] during the failure window showed only small
     * (len=84) broadcast noise -- meaning REAL, sizeable inbound data
     * (very plausibly A-MSDU-aggregated under real throughput, e.g. a
     * concurrent large download) was being received and counted, but
     * never actually reaching deliverEthernet(). This function is the
     * one place that could happen silently: the malformed/truncated-
     * subframe check above `break`s the ENTIRE parse on the first bad
     * subframe with no logging, discarding every subframe packed into
     * that A-MSDU, not just the bad one. Logged once/sec whenever a
     * non-trivial amount of data (len > 100 bytes -- i.e. plausibly a
     * real multi-subframe A-MSDU, not just a stray 2-byte leftover)
     * was NOT fully consumed (`pos` stops well short of `len`) or
     * nothing was delivered from it at all. */
    if ((len - pos) > 100 || (len > 100 && delivered == 0)) {
        static uint64_t s_last_amsdu_log_ticks = 0;
        uint64_t now_ticks = mach_absolute_time();
        if ((now_ticks - s_last_amsdu_log_ticks) > 1000000000ULL) {
            IOLog("rtl8188ee: [amsdudiag] len=%u consumed=%u delivered=%u "
                  "remaining=%u\n", len, pos, delivered, len - pos);
            s_last_amsdu_log_ticks = now_ticks;
        }
    }
}

/* ------------------------------------------------------------------ */
/*  RX A-MPDU reorder buffer                                            */
/* ------------------------------------------------------------------ */

void RTL8188EEIEEE80211::rxBaSetup(uint8_t tid, uint16_t ssn, uint16_t bufsize)
{
    if (tid >= kRxBaNumTid) return;
    if (bufsize == 0 || bufsize > kRxBaMaxBuf) bufsize = kRxBaMaxBuf;

    IOLockLock(_rxBaLock);
    RxReorder *r = _rxBa[tid];
    if (!r) {
        r = (RxReorder *)IOMallocZero(sizeof(RxReorder));
        _rxBa[tid] = r;
    } else {
        for (uint32_t i = 0; i < kRxBaMaxBuf; i++)
            if (r->buf[i]) { kfree_skb(r->buf[i]); r->buf[i] = nullptr; }
    }
    if (r) {
        r->active  = true;
        r->headSn  = (uint16_t)(ssn & 0xFFF);
        r->bufSize = bufsize;
        r->stored  = 0;
    }
    IOLockUnlock(_rxBaLock);
}

void RTL8188EEIEEE80211::rxBaTeardown(uint8_t tid)
{
    if (tid >= kRxBaNumTid) return;
    struct sk_buff *freelist[kRxBaMaxBuf];
    uint32_t nf = 0;

    IOLockLock(_rxBaLock);
    RxReorder *r = _rxBa[tid];
    if (r) {
        for (uint32_t i = 0; i < kRxBaMaxBuf; i++)
            if (r->buf[i]) { freelist[nf++] = r->buf[i]; r->buf[i] = nullptr; }
        _rxBa[tid] = nullptr;
    }
    IOLockUnlock(_rxBaLock);

    if (r) {
        IOFree(r, sizeof(RxReorder));
        for (uint32_t i = 0; i < nf; i++)
            kfree_skb(freelist[i]);
    }
}

void RTL8188EEIEEE80211::rxBaTeardownAll()
{
    for (uint8_t tid = 0; tid < kRxBaNumTid; tid++)
        rxBaTeardown(tid);
    /* Deliberately do NOT cancel _reorderTimer here: teardown can run on a
     * different workloop than the timer, and a stray fire is harmless (it finds
     * every TID inactive/empty and does nothing). */
}

void RTL8188EEIEEE80211::rxReorderInput(uint8_t tid, struct sk_buff *skb, uint16_t sn)
{
    struct sk_buff *out[kRxBaMaxBuf];
    uint32_t nout = 0;
    bool needTimer = false;

    IOLockLock(_rxBaLock);
    RxReorder *r = _rxBa[tid];
    if (!r || !r->active) {            /* torn down between dispatch and here */
        IOLockUnlock(_rxBaLock);
        deliverDataFrame(skb);
        return;
    }

    uint16_t rel = (uint16_t)((sn - r->headSn) & 0xFFF);
    if (rel >= 2048) {                 /* before the window: stale / duplicate */
        IOLockUnlock(_rxBaLock);
        kfree_skb(skb);
        return;
    }

    if (rel >= r->bufSize) {
        /* sn is ahead of the window — slide the window up, releasing buffered
         * frames that fall out the bottom (in order; missing ones are lost). */
        uint16_t newHead = (uint16_t)((sn + 1 - r->bufSize) & 0xFFF);
        while (((newHead - r->headSn) & 0xFFF) != 0 &&
               ((newHead - r->headSn) & 0xFFF) < 2048 && nout < kRxBaMaxBuf) {
            uint16_t hidx = r->headSn % kRxBaMaxBuf;
            if (r->buf[hidx]) {
                out[nout++] = r->buf[hidx];
                r->buf[hidx] = nullptr;
                r->stored--;
            }
            r->headSn = (uint16_t)((r->headSn + 1) & 0xFFF);
        }
    }

    uint16_t idx = sn % kRxBaMaxBuf;
    if (r->buf[idx]) {                 /* duplicate within the window */
        kfree_skb(skb);
    } else {
        r->buf[idx] = skb;
        r->stored++;
    }

    /* Release the in-order run starting at head. */
    while (r->stored > 0 && nout < kRxBaMaxBuf) {
        uint16_t hidx = r->headSn % kRxBaMaxBuf;
        if (!r->buf[hidx]) break;
        out[nout++] = r->buf[hidx];
        r->buf[hidx] = nullptr;
        r->stored--;
        r->headSn = (uint16_t)((r->headSn + 1) & 0xFFF);
    }
    needTimer = (r->stored > 0);
    IOLockUnlock(_rxBaLock);

    for (uint32_t i = 0; i < nout; i++)
        deliverDataFrame(out[i]);

    if (needTimer)
        rxReorderArmTimer();
}

void RTL8188EEIEEE80211::rxReorderArmTimer()
{
    if (_reorderTimer)
        _reorderTimer->setTimeoutMS(kReorderTimeoutMs);
}

/* Timer: a hole has persisted past the reorder timeout (the missing frame is
 * not coming).  Force progress by releasing past the first hole on each TID. */
void RTL8188EEIEEE80211::rxReorderFlushStale()
{
    struct sk_buff *out[kRxBaMaxBuf];
    uint32_t nout = 0;
    bool again = false;

    IOLockLock(_rxBaLock);
    for (uint8_t tid = 0; tid < kRxBaNumTid; tid++) {
        RxReorder *r = _rxBa[tid];
        if (!r || !r->active || r->stored == 0) continue;

        /* Skip leading holes (lost frames), then release the next run. */
        uint32_t guard = 0;
        while (r->stored > 0 && guard < 4096) {
            uint16_t hidx = r->headSn % kRxBaMaxBuf;
            if (r->buf[hidx]) break;
            r->headSn = (uint16_t)((r->headSn + 1) & 0xFFF);
            guard++;
        }
        while (r->stored > 0 && nout < kRxBaMaxBuf) {
            uint16_t hidx = r->headSn % kRxBaMaxBuf;
            if (!r->buf[hidx]) break;
            out[nout++] = r->buf[hidx];
            r->buf[hidx] = nullptr;
            r->stored--;
            r->headSn = (uint16_t)((r->headSn + 1) & 0xFFF);
        }
        if (r->stored > 0) again = true;
    }
    IOLockUnlock(_rxBaLock);

    for (uint32_t i = 0; i < nout; i++)
        deliverDataFrame(out[i]);

    if (again)
        rxReorderArmTimer();
}

void RTL8188EEIEEE80211::reorderTimerFired(OSObject *owner, IOTimerEventSource *)
{
    RTL8188EEIEEE80211 *self = OSDynamicCast(RTL8188EEIEEE80211, owner);
    if (self) self->rxReorderFlushStale();
}

/* ------------------------------------------------------------------ */
/*  TX status                                                           */
/* ------------------------------------------------------------------ */

void RTL8188EEIEEE80211::txStatus(struct sk_buff *skb)
{
    /* Nothing to do — skb freed by caller */
}

/*
 * Pick the operating channel width for the connection and program it into
 * hw->conf.chandef (consumed by rtw_set_channel via connect_hw_setup).
 *
 * We parse the AP's HT Operation (EID 61) and VHT Operation (EID 192) from the
 * cached beacon IEs to learn the BSS width, then cap to what the chip supports
 * (from its band caps).  Without this the link is pinned to 20 MHz — e.g. an
 * 80 MHz VHT AP gives 173 Mbps (20 MHz MCS8) instead of 866 Mbps (80 MHz MCS9).
 * TKIP links stay 20 MHz (HT disallowed — see htAllowed()).
 */
void RTL8188EEIEEE80211::setConnectedChandef(struct ieee80211_channel *chan)
{
    _hw->conf.chandef.chan         = chan;
    _hw->conf.chandef.width        = NL80211_CHAN_WIDTH_20_NOHT;
    _hw->conf.chandef.center_freq1 = chan->center_freq;
    _connChanWidth = 20;

    if (!htAllowed())
        return;

    enum nl80211_band bnd =
        (_targetBSS.channel > 14) ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
    struct ieee80211_supported_band *sb =
        (_hw->wiphy) ? _hw->wiphy->bands[bnd] : nullptr;
    if (!sb) return;

    bool chip40 = (sb->ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40) != 0;
    bool chip80 = chip40 && bnd == NL80211_BAND_5GHZ && sb->vht_cap.vht_supported;

    /* Parse HT/VHT Operation from the cached beacon IEs. */
    int     sco        = 0;      /* HT secondary-channel offset: 1=above 3=below */
    bool    htStaWidth = false;  /* HT "STA Channel Width" (40 MHz allowed)      */
    int     vhtWidth   = 0;      /* VHT op channel width: >=1 means 80 MHz        */
    uint8_t vhtSeg0    = 0;      /* VHT center-frequency segment 0 (center chan)  */
    const uint8_t *ies = _targetBSS.ies;
    uint16_t ielen     = _targetBSS.ies_len;
    for (uint16_t i = 0; i + 2 <= ielen; ) {
        uint8_t id = ies[i], len = ies[i + 1];
        if ((uint32_t)i + 2 + len > ielen) break;
        const uint8_t *d = ies + i + 2;
        if (id == WLAN_EID_HT_OPERATION && len >= 2) {
            sco        = d[1] & 0x03;
            htStaWidth = (d[1] & 0x04) != 0;
        } else if (id == WLAN_EID_VHT_OPERATION && len >= 3) {
            vhtWidth = d[0];
            vhtSeg0  = d[1];
        }
        i += 2 + len;
    }

    /* 40 MHz (HT). */
    if (chip40 && htStaWidth && (sco == 1 || sco == 3)) {
        _connChanWidth = 40;
        _hw->conf.chandef.width = NL80211_CHAN_WIDTH_40;
        _hw->conf.chandef.center_freq1 =
            (uint32_t)((int)chan->center_freq + (sco == 1 ? 10 : -10));
    }

    /* 80 MHz (VHT) — overrides 40 when the AP runs an 80 MHz BSS.  width==1 is
     * the 80/160/80+80 indicator; seg0 is the 80 MHz center either way, so we
     * use it and cap to 80 (the chip's max).  Deprecated width 2/3 are ignored. */
    if (chip80 && vhtWidth == 1 && vhtSeg0 != 0) {
        _connChanWidth = 80;
        _hw->conf.chandef.width = NL80211_CHAN_WIDTH_80;
        _hw->conf.chandef.center_freq1 = (uint32_t)(5000 + 5 * vhtSeg0);
    }

    IOLog("rtl8188ee: connected chandef: %u MHz (primary=%u cf1=%u)\n",
          _connChanWidth, chan->center_freq, _hw->conf.chandef.center_freq1);
}

/* ------------------------------------------------------------------ */
/*  Scan                                                                */
/* ------------------------------------------------------------------ */

void RTL8188EEIEEE80211::restoreConnectedChannel()
{
    if (_scanReturnState != RTL8188EE_STATE_CONNECTED || !_hw || !_vif)
        return;

    struct ieee80211_channel *chan = nullptr;
    for (int b = 0; b < NL80211_NUM_BANDS && !chan; b++) {
        struct ieee80211_supported_band *band =
            (_hw->wiphy) ? _hw->wiphy->bands[b] : nullptr;
        if (!band) continue;
        for (int j = 0; j < band->n_channels; j++) {
            if (band->channels[j].hw_value == _targetBSS.channel) {
                chan = &band->channels[j];
                chan->band = band->band;
                break;
            }
        }
    }

    if (chan) {
        setConnectedChandef(chan);
    } else {
        IOLog("rtl8188ee: scan restore: ch=%u not in band table\n",
              _targetBSS.channel);
    }

    rtlwifi_restore_connected_hw(_hw, _vif, _targetBSS.bssid);

    struct ieee80211_bss_conf *bss = &_vif->bss_conf;
    bss->bssid = bss->bssid_buf;
    memcpy(bss->bssid_buf, _targetBSS.bssid, ETH_ALEN);
    bss->assoc = true;
    bss->aid   = _assocAID;
    _vif->cfg.assoc = true;
    _vif->cfg.aid   = _assocAID;
}

bool RTL8188EEIEEE80211::abortActiveScan(bool waitForIdle)
{
    if (_state != RTL8188EE_STATE_SCANNING)
        return true;

    RTL8188EEState returnState = _scanReturnState;
    if (_manualScanChannelCount) {
        _manualScanAbort = true;
    } else if (_hw && _hw->ops && _hw->ops->cancel_hw_scan) {
        _hw->ops->cancel_hw_scan(_hw, _vif);
    }

    if (!waitForIdle)
        return true;

    for (int i = 0; i < 40 && _state == RTL8188EE_STATE_SCANNING; i++)
        IOSleep(50);

    if (_state == RTL8188EE_STATE_SCANNING) {
        if (_manualScanChannelCount)
            return false;
        if (returnState == RTL8188EE_STATE_CONNECTED)
            restoreConnectedChannel();
        _state = (returnState == RTL8188EE_STATE_IDLE) ?
            RTL8188EE_STATE_IDLE : returnState;
        _scanReturnState = RTL8188EE_STATE_IDLE;
        _manualScanChannelCount = 0;
        _manualScanOnHomeChannel = false;
    }

    return _state != RTL8188EE_STATE_SCANNING;
}

void RTL8188EEIEEE80211::scanDone(bool aborted)
{
    if (!aborted) {
        IOLockLock(_bssLock);
        RTL8188EEBSS **link = &_bssList;
        while (*link) {
            RTL8188EEBSS *b = *link;
            RTL8188EEState effectiveState =
                (_state == RTL8188EE_STATE_SCANNING) ? _scanReturnState : _state;
            bool isTarget = (effectiveState == RTL8188EE_STATE_CONNECTED ||
                             effectiveState == RTL8188EE_STATE_HANDSHAKING) &&
                            memcmp(b->bssid, _targetBSS.bssid, 6) == 0;
            uint32_t age = _scanGeneration - b->last_seen_scan;

            if (!isTarget && age > 3) {
                *link = b->next;
                IOFree(b, sizeof(*b));
                if (_bssCount)
                    _bssCount--;
                continue;
            }

            link = &b->next;
        }
        IOLockUnlock(_bssLock);
    }

    if (_state == RTL8188EE_STATE_SCANNING) {
        RTL8188EEState returnState = _scanReturnState;
        if (returnState == RTL8188EE_STATE_CONNECTED && _manualScanChannelCount)
            restoreConnectedChannel();
        _state = (returnState == RTL8188EE_STATE_IDLE) ?
            RTL8188EE_STATE_IDLE : returnState;
        _scanReturnState = RTL8188EE_STATE_IDLE;
        _manualScanOnHomeChannel = false;
    }

    /* findings.md Section 103: distinguishes "no RX at all during the
     * scan window" from "RX happened but none were beacon/probe-resp
     * frames processScanResult() would have used" -- logged once per
     * scan completion so this is visible without a separate query. */
    IOLog("rtl8188ee: scan complete (aborted=%d): rxFrameCount=%u "
          "rxScanRelevantCount=%u bssCount=%u\n",
          aborted, _rxFrameCount, _rxScanRelevantCount, _bssCount);
}

IOReturn RTL8188EEIEEE80211::cmdScan()
{
    if (_state != RTL8188EE_STATE_IDLE)
        return kIOReturnBusy;
    if (!_hw || !_hw->ops) return kIOReturnNotReady;
    RTL8188EEState returnState = _state;

    IOLockLock(_bssLock);
    _scanGeneration++;
    if (_scanGeneration == 0) {
        _scanGeneration = 1;
        for (RTL8188EEBSS *b = _bssList; b; b = b->next)
            b->last_seen_scan = 1;
    }
    IOLockUnlock(_bssLock);

    _scanReturnState = (returnState == RTL8188EE_STATE_CONNECTED) ?
        returnState : RTL8188EE_STATE_IDLE;
    _state = RTL8188EE_STATE_SCANNING;

    struct ieee80211_scan_request req = {};
    struct ieee80211_channel *chans[256];
    int n_chans = 0;
    
    if (_hw->wiphy) {
        for (int i = 0; i < NL80211_NUM_BANDS; i++) {
            struct ieee80211_supported_band *band = _hw->wiphy->bands[i];
            if (!band) continue;
            for (int j = 0; j < band->n_channels; j++) {
                if (n_chans < 256) {
                    /* Only scan enabled channels */
                    if (!(band->channels[j].flags & IEEE80211_CHAN_DISABLED)) {
                        band->channels[j].band = band->band;
                        chans[n_chans++] = &band->channels[j];
                    }
                }
            }
        }
    }

    if (n_chans == 0) {
        IOLog("rtl8188ee: scan has no enabled channels\n");
        _state = returnState;
        _scanReturnState = RTL8188EE_STATE_IDLE;
        return kIOReturnNotReady;
    }

    if (!_hw->ops->hw_scan || !rtlwifi_hw_scan_supported(_hw)) {
        if (!_manualScanTC) {
            _state = returnState;
            _scanReturnState = RTL8188EE_STATE_IDLE;
            return kIOReturnNotReady;
        }

        _manualScanChannelCount = (uint32_t)n_chans;
        for (int i = 0; i < n_chans; i++)
            _manualScanChannels[i] = chans[i];
        _manualScanAbort = false;
        _manualScanOnHomeChannel = false;
        _rxFrameCount = 0;
        _rxScanRelevantCount = 0;

        if (!_manualScanFallbackLogged) {
            IOLog("rtl8188ee: scan offload unavailable, using passive channel scan (%d channels)\n",
                  n_chans);
            _manualScanFallbackLogged = true;
        }
        thread_call_enter(_manualScanTC);

        _timeoutMs = (_scanReturnState == RTL8188EE_STATE_CONNECTED) ?
            30000 : 12000;
        uint64_t d;
        clock_interval_to_deadline(_timeoutMs, kMillisecondScale, &d);
        _timer->wakeAtTime(d);
        return kIOReturnSuccess;
    }
    
    req.req.channels = chans;
    req.req.n_channels = n_chans;

    _rxFrameCount = 0;  /* reset diagnostic counter at scan start */
    _rxScanRelevantCount = 0;

    int hw_scan_ret = _hw->ops->hw_scan(_hw, _vif, &req);
    if (hw_scan_ret != 0) {
        IOLog("rtl8188ee: hw_scan returned %d -- falling back to passive scan\n",
              hw_scan_ret);
        if (_manualScanTC) {
            _manualScanChannelCount = (uint32_t)n_chans;
            for (int i = 0; i < n_chans; i++)
                _manualScanChannels[i] = chans[i];
            _manualScanAbort = false;
            _manualScanOnHomeChannel = false;
            _rxFrameCount = 0;
            _rxScanRelevantCount = 0;
            thread_call_enter(_manualScanTC);

            _timeoutMs = (_scanReturnState == RTL8188EE_STATE_CONNECTED) ?
                30000 : 12000;
            uint64_t d;
            clock_interval_to_deadline(_timeoutMs, kMillisecondScale, &d);
            _timer->wakeAtTime(d);
            return kIOReturnSuccess;
        }
        _state = returnState;
        _scanReturnState = RTL8188EE_STATE_IDLE;
        return kIOReturnError;
    }
    /* Timeout: if scan doesn't complete in 10s */
    _timeoutMs = 10000;
    uint64_t d; clock_interval_to_deadline(_timeoutMs, kMillisecondScale, &d); _timer->wakeAtTime(d);
    return kIOReturnSuccess;
}

void RTL8188EEIEEE80211::manualScanTCFn(thread_call_param_t self, thread_call_param_t)
{
    ((RTL8188EEIEEE80211 *)self)->runManualScan();
}

void RTL8188EEIEEE80211::runManualScan()
{
    if (!_hw || !_vif) {
        scanDone(true);
        _manualScanChannelCount = 0;
        return;
    }

    uint32_t count = _manualScanChannelCount;
    if (count > 256)
        count = 256;
    bool connectedScan = (_scanReturnState == RTL8188EE_STATE_CONNECTED);

    /* mac_addr NULL: this port does not do randomized-MAC probe
     * scanning, so there is no per-scan MAC to hand rtl_ops-
     * >sw_scan_start(); rtlwifi_sw_scan_start() passes it straight
     * through to hw->ops->sw_scan_start() unchanged (rtlwifi_compat.c),
     * and real rtl_op_sw_scan_start() only consults it for that
     * randomization path — Bucket D, findings.md Section 81.2/83.2. */
    rtlwifi_sw_scan_start(_hw, _vif, NULL);

    for (uint32_t i = 0; i < count && !_manualScanAbort; i++) {
        struct ieee80211_channel *chan = _manualScanChannels[i];
        if (!chan)
            continue;

        _manualScanOnHomeChannel = false;

        if (connectedScan) {
            restoreConnectedChannel();
            txNullFunc(true);
            IOSleep(10);
        }

        _hw->conf.chandef.chan = chan;
        _hw->conf.chandef.width = NL80211_CHAN_WIDTH_20_NOHT;
        _hw->conf.chandef.center_freq1 = chan->center_freq;

        rtlwifi_sw_scan_switch_channel(_hw);

        bool passiveOnly = (chan->flags &
            (IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR)) != 0;
        if (!passiveOnly)
            txProbeRequest();

        /* Active channels can use a short probe dwell. Passive/DFS channels
         * still need a beacon-listen dwell. */
        IOSleep(passiveOnly ? 140 : 70);

        if (connectedScan && !_manualScanAbort) {
            restoreConnectedChannel();
            txNullFunc(false);
            _manualScanOnHomeChannel = true;
            IOSleep(80);
        }
    }

    _manualScanOnHomeChannel = false;
    rtlwifi_sw_scan_complete(_hw, _vif);
    if (connectedScan) {
        restoreConnectedChannel();
        txNullFunc(false);
    }
    scanDone(_manualScanAbort);
    _manualScanAbort = false;
    _manualScanChannelCount = 0;
}

/* ------------------------------------------------------------------ */
/*  Connect                                                             */
/* ------------------------------------------------------------------ */

IOReturn RTL8188EEIEEE80211::cmdConnect(const char *ssid, const char *password)
{
    IOLog("rtl8188ee: cmdConnect ENTER state=%d\n", (int)_state);
    if (_state == RTL8188EE_STATE_SCANNING && !abortActiveScan(true)) {
        IOLog("rtl8188ee: cmdConnect -> kIOReturnBusy (scanning, abort failed)\n");
        return kIOReturnBusy;
    }
    if (_state != RTL8188EE_STATE_IDLE) {
        IOLog("rtl8188ee: cmdConnect -> kIOReturnBusy (state != IDLE, state=%d)\n", (int)_state);
        return kIOReturnBusy;
    }
    if (!ssid) {
        IOLog("rtl8188ee: cmdConnect -> kIOReturnBadArgument (null ssid)\n");
        return kIOReturnBadArgument;
    }
    clearKeys();
    releaseSta();

    /* Find the SSID in our BSS list */
    IOLockLock(_bssLock);
    RTL8188EEBSS *target = nullptr;
    int bss_count = 0;
    for (RTL8188EEBSS *b = _bssList; b; b = b->next) {
        bss_count++;
        if (strlen(b->ssid) == strlen(ssid) &&
            memcmp(b->ssid, ssid, strlen(ssid)) == 0) {
            target = b;
            break;
        }
    }
    if (!target) {
        IOLockUnlock(_bssLock);
        IOLog("rtl8188ee: cmdConnect -> kIOReturnNotFound (ssid not in list, list had %d entries)\n", bss_count);
        return kIOReturnNotFound;
    }
    IOLog("rtl8188ee: cmdConnect found target BSS\n");
    memcpy(&_targetBSS, target, sizeof(_targetBSS));
    IOLockUnlock(_bssLock);

    strlcpy(_password, password ? password : "", sizeof(_password));
    _wpa2 = (_targetBSS.cipher == WLAN_CIPHER_SUITE_CCMP);
    _state = RTL8188EE_STATE_AUTHENTICATING;

    /* Run doAuthenticate on a background thread_call so the IOUserClient
     * call returns immediately.  The connect machinery (channel change,
     * mutex acquisition, TX) must not block the MIG thread. */
    if (_connectTC)
        thread_call_enter(_connectTC);
    return kIOReturnSuccess;
}

void RTL8188EEIEEE80211::connectTCFn(thread_call_param_t self, thread_call_param_t)
{
    ((RTL8188EEIEEE80211 *)self)->doAuthenticate();
}

void RTL8188EEIEEE80211::doAuthenticate()
{
    if (!_hw || !_vif) return;

    _rxAuthFrameCount = 0;  /* reset [authrxdiag] counter for this attempt */

    IOLog("rtl8188ee: doAuthenticate entry — BSSID %02x:%02x:%02x:%02x:%02x:%02x ch=%u\n",
          _targetBSS.bssid[0], _targetBSS.bssid[1], _targetBSS.bssid[2],
          _targetBSS.bssid[3], _targetBSS.bssid[4], _targetBSS.bssid[5],
          _targetBSS.channel);

    /* Wait for RTW_FLAG_SCANNING to clear.
     * The flag is cleared inside rtw_core_scan_complete() which runs under
     * rtwdev->mutex in the c2h_work thread. */
    for (int i = 0; i < 100; i++) {
        if (!rtlwifi_is_scanning()) break;
        IOSleep(50);
    }
    IOLog("rtl8188ee: doAuthenticate: scan flag clear\n");

    /* Firmware settle delay.
     *
     * After HW scan the firmware needs ~200-500 ms to fully exit its
     * internal scan-mode critical section before it can safely process
     * channel-switch register writes.  On Linux/FreeBSD this gap is filled
     * naturally by the wpa_supplicant userspace round-trip; we must add it
     * explicitly.  Without this, rtw_set_channel's BB/RF MMIO reads hit the
     * chip while the firmware is still transitioning → PCIe bus hang →
     * system freeze.  500 ms is comfortably below the watch-dog LPS timer
     * (~2 s), so the chip stays awake. */
    IOSleep(500);
    IOLog("rtl8188ee: doAuthenticate: firmware settled\n");

    /* ----- 1. Channel switch + BSSID (single mutex section) ----- *
     *
     * We call rtlwifi_connect_hw_setup() instead of ops->config +
     * ops->bss_info_changed because rtl_op_bss_info_changed()'s
     * BSS_CHANGED_BSSID branch calls rtl_lps_leave() on disconnect,
     * a polling-read wake sequence. If the chip is slow to respond,
     * those reads stall the calling CPU core indefinitely (PCIe
     * timeout → system freeze). Confirmed via live rtlwifi core.c
     * read, findings.md Section 81.2/85.4 follow-up.
     *
     * rtlwifi_connect_hw_setup() holds rtlpriv->locks.conf_mutex, calls
     * rtlpriv->cfg->ops->switch_channel() (MMIO writes) and
     * rtlpriv->cfg->ops->set_hw_reg(HW_VAR_BSSID) directly — no reads
     * that can stall, and no LPS wake sequence. */
    struct ieee80211_channel *chan = nullptr;
    for (int b = 0; b < NL80211_NUM_BANDS && !chan; b++) {
        struct ieee80211_supported_band *band =
            (_hw->wiphy) ? _hw->wiphy->bands[b] : nullptr;
        if (!band) continue;
        for (int j = 0; j < band->n_channels; j++) {
            if (band->channels[j].hw_value == _targetBSS.channel) {
                chan = &band->channels[j];
                /* The channel tables omit the per-channel .band field (Linux
                 * fills it in at wiphy_register, which we don't run), so 5GHz
                 * channels otherwise report band 0 == 2GHz.  Backfill it from
                 * the parent band so chandef.chan->band and rx_status->band
                 * are correct. */
                chan->band = band->band;
                break;
            }
        }
    }
    if (chan) {
        setConnectedChandef(chan);
        IOLog("rtl8188ee: doAuthenticate: calling connect_hw_setup ch=%u\n",
              _targetBSS.channel);
        rtlwifi_connect_hw_setup(_hw, _vif, _targetBSS.bssid);
        IOLog("rtl8188ee: doAuthenticate: connect_hw_setup done\n");
    } else {
        IOLog("rtl8188ee: doAuthenticate: ch=%u not in band table — "
              "skipping channel switch, sending auth anyway\n",
              _targetBSS.channel);
        /* Still set BSSID even if channel is unknown */
        rtlwifi_connect_hw_setup(_hw, _vif, _targetBSS.bssid);
    }

    /* Also update the vif bss_conf bssid so any driver-internal code
     * that reads it sees the right value. */
    struct ieee80211_bss_conf *bss = &_vif->bss_conf;
    bss->bssid = bss->bssid_buf;
    memcpy(bss->bssid_buf, _targetBSS.bssid, 6);
    bss->assoc = false;
    bss->aid   = 0;

    /* ----- 2. Send Authentication frame ----- */
    IOLog("rtl8188ee: doAuthenticate: building auth frame\n");
    uint8_t auth[30] = {};
    uint32_t authlen = 0;
    buildAuthReq(auth, &authlen);
    IOLog("rtl8188ee: doAuthenticate: transmitting auth frame (%u bytes)\n", authlen);
    txMgmtFrame(auth, authlen);
    IOLog("rtl8188ee: doAuthenticate: auth frame sent — waiting for response\n");

    _state = RTL8188EE_STATE_AUTHENTICATING;
    uint64_t d; clock_interval_to_deadline(3000, kMillisecondScale, &d);
    _timer->wakeAtTime(d);
}

void RTL8188EEIEEE80211::doAssociate()
{
    if (!_hw || !_vif) return;

    uint8_t assoc[256] = {};
    uint32_t assoclen  = 0;
    buildAssocReq(assoc, &assoclen);
    txMgmtFrame(assoc, assoclen);

    _state = RTL8188EE_STATE_ASSOCIATING;
    uint64_t d; clock_interval_to_deadline(3000, kMillisecondScale, &d); _timer->wakeAtTime(d);
}

void RTL8188EEIEEE80211::processAssocResponse(struct sk_buff *skb)
{
    /* Assoc-resp body (after 24-byte 802.11 hdr):
     * capability(2), status(2), AID(2), [IEs...] */
    /* Reject an assoc response that isn't from our target AP (see auth path). */
    struct ieee80211_hdr_3addr *h3 = (struct ieee80211_hdr_3addr *)skb->data;
    if (memcmp(h3->addr3, _targetBSS.bssid, 6) != 0) {
        IOLog("rtl8188ee: assoc resp from %02x:%02x:%02x:%02x:%02x:%02x "
              "!= target BSSID — ignoring\n",
              h3->addr3[0], h3->addr3[1], h3->addr3[2],
              h3->addr3[3], h3->addr3[4], h3->addr3[5]);
        kfree_skb(skb);
        return;   /* stay in ASSOCIATING; timeout fires if no real response */
    }

    const uint8_t *body    = skb->data + sizeof(struct ieee80211_hdr_3addr);
    uint32_t       bodylen = skb->len  - sizeof(struct ieee80211_hdr_3addr);
    kfree_skb(skb);

    if (bodylen < 6) {
        IOLog("rtl8188ee: assoc-resp too short\n");
        _state = RTL8188EE_STATE_IDLE;
        return;
    }
    uint16_t status = (uint16_t)(body[2] | (body[3] << 8));
    uint16_t aid    = (uint16_t)((body[4] | (body[5] << 8)) & 0x3FFF);

    if (status != 0) {
        IOLog("rtl8188ee: assoc failed status=%u\n", status);
        _state = RTL8188EE_STATE_IDLE;
        return;
    }
    IOLog("rtl8188ee: associated! AID=%u\n", aid);
    _assocAID = aid;

    /* ----- 1. Allocate and register peer STA ----- */
    if (_sta == nullptr && _hw->ops && _hw->ops->sta_add) {
        size_t sta_sz = sizeof(struct ieee80211_sta) + _hw->sta_data_size;
        _sta = (struct ieee80211_sta *)IOMallocZero(sta_sz);
        if (_sta) {
            _staAllocSize = sta_sz;
            memcpy(_sta->addr, _targetBSS.bssid, ETH_ALEN);
            _sta->aid  = aid;
            _sta->wme  = true;

            /* Populate supported rates so rtw_update_sta_info() builds a
             * non-empty rate-adaptation mask. */
            _sta->deflink.supp_rates[NL80211_BAND_2GHZ] = 0xFFF; /* CCK+OFDM */
            _sta->deflink.supp_rates[NL80211_BAND_5GHZ] = 0xFF;  /* OFDM     */
            _sta->deflink.bandwidth =
                (_connChanWidth == 80) ? IEEE80211_STA_RX_BW_80 :
                (_connChanWidth == 40) ? IEEE80211_STA_RX_BW_40 :
                                         IEEE80211_STA_RX_BW_20;

            /* Mirror the chip's HT/VHT capabilities onto the peer STA so
             * rtw_update_sta_info() (invoked by sta_add) builds a firmware
             * rate-adaptation mask that includes HT/VHT MCS rates instead of
             * legacy-only.  This MUST match what buildAssocReq() advertised to
             * the AP.  Operation is held to 20 MHz (clear the 40 MHz HT bits)
             * to match the 20 MHz PHY. */
            enum nl80211_band sta_band =
                (_targetBSS.channel > 14) ? NL80211_BAND_5GHZ
                                          : NL80211_BAND_2GHZ;
            struct ieee80211_supported_band *sband =
                (_hw->wiphy) ? _hw->wiphy->bands[sta_band] : nullptr;
            if (htAllowed() && sband) {
                _sta->deflink.ht_cap = sband->ht_cap;
                if (_connChanWidth < 40)
                    _sta->deflink.ht_cap.cap &=
                        ~(uint16_t)(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
                                    IEEE80211_HT_CAP_SGI_40 |
                                    IEEE80211_HT_CAP_DSSSCCK40);
                if (sta_band == NL80211_BAND_5GHZ)
                    _sta->deflink.vht_cap = sband->vht_cap;
            }

            _hw->ops->sta_add(_hw, _vif, _sta);
            rtlwifi_set_vif_sta(_vif, _sta);
        }
    }

    /* ----- 2. Notify driver of full association ----- */
    if (_hw->ops && _hw->ops->bss_info_changed) {
        struct ieee80211_bss_conf *bss = &_vif->bss_conf;
        bss->assoc = true;
        bss->aid   = aid;
        bss->qos   = true;
        bss->bssid = bss->bssid_buf;
        memcpy(bss->bssid_buf, _targetBSS.bssid, ETH_ALEN);
        _vif->cfg.assoc = true;
        _vif->cfg.aid   = aid;
        _hw->ops->bss_info_changed(_hw, _vif, bss,
            BSS_CHANGED_ASSOC | BSS_CHANGED_QOS);
    }

    if (_wpa2) {
        _state = RTL8188EE_STATE_HANDSHAKING;
        IOLog("rtl8188ee: WPA2 — waiting for EAPOL M1\n");
        /* Derive PMK from passphrase now */
        derivePMK((uint8_t *)_password, (uint8_t *)_targetBSS.ssid,
                  _targetBSS.ssid_len, _pmk);
        uint64_t d;
        clock_interval_to_deadline(8000, kMillisecondScale, &d);
        _timer->wakeAtTime(d);
    } else {
        _state = RTL8188EE_STATE_CONNECTED;
        if (_parent)
            _parent->setLinkStatus(kIONetworkLinkActive | kIONetworkLinkValid);
        startTxAggregation();   /* negotiate uplink A-MPDU now the link is up */
        _timer->cancelTimeout();
    }
}

bool RTL8188EEIEEE80211::buildAuthReq(uint8_t *buf, uint32_t *len)
{
    /* 802.11 Authentication frame (open system, seq 1) */
    struct ieee80211_hdr_3addr *hdr = (struct ieee80211_hdr_3addr *)buf;
    hdr->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH);
    hdr->duration_id   = 0;
    memcpy(hdr->addr1, _targetBSS.bssid, 6);
    memcpy(hdr->addr2, _macAddr, 6);
    memcpy(hdr->addr3, _targetBSS.bssid, 6);
    hdr->seq_ctrl = cpu_to_le16((uint16_t)(_txSeq++ << 4));

    uint8_t *body = buf + sizeof(*hdr);
    /* Algorithm: 0 (Open), Transaction: 1, Status: 0 */
    body[0] = 0; body[1] = 0; /* algorithm */
    body[2] = 1; body[3] = 0; /* transaction seq */
    body[4] = 0; body[5] = 0; /* status code */
    *len = sizeof(*hdr) + 6;
    return true;
}

bool RTL8188EEIEEE80211::buildAssocReq(uint8_t *buf, uint32_t *len)
{
    struct ieee80211_hdr_3addr *hdr = (struct ieee80211_hdr_3addr *)buf;
    hdr->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_REQ);
    hdr->duration_id   = 0;
    memcpy(hdr->addr1, _targetBSS.bssid, 6);
    memcpy(hdr->addr2, _macAddr, 6);
    memcpy(hdr->addr3, _targetBSS.bssid, 6);
    hdr->seq_ctrl = cpu_to_le16((uint16_t)(_txSeq++ << 4));

    uint8_t *body = buf + sizeof(*hdr);
    /* Capability: ESS, Short Preamble, and Privacy for encrypted APs. */
    uint16_t cap = 0x0431;
    if (_wpa2)
        cap |= 0x0010;
    body[0] = (uint8_t)(cap & 0xff);
    body[1] = (uint8_t)(cap >> 8);
    /* Listen interval: 10 */
    body[2] = 10; body[3] = 0;
    body += 4;

    /* SSID IE */
    body[0] = WLAN_EID_SSID;
    body[1] = (uint8_t)_targetBSS.ssid_len;
    memcpy(body + 2, _targetBSS.ssid, _targetBSS.ssid_len);
    body += 2 + _targetBSS.ssid_len;

    /* Supported rates. */
    static const uint8_t rates_2g[] = {
        0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24
    };
    static const uint8_t rates_5g[] = {
        0x8c, 0x12, 0x98, 0x24, 0x30, 0x48, 0x60, 0x6c
    };
    static const uint8_t ext_rates_2g[] = {
        0x30, 0x48, 0x60, 0x6c
    };
    const uint8_t *rates =
        (_targetBSS.channel > 14) ? rates_5g : rates_2g;
    uint8_t rates_len =
        (_targetBSS.channel > 14) ? sizeof(rates_5g) : sizeof(rates_2g);

    body[0] = WLAN_EID_SUPP_RATES;
    body[1] = rates_len;
    memcpy(body + 2, rates, rates_len);
    body += 2 + rates_len;

    if (_targetBSS.channel <= 14) {
        body[0] = WLAN_EID_EXT_SUPP_RATES;
        body[1] = sizeof(ext_rates_2g);
        memcpy(body + 2, ext_rates_2g, sizeof(ext_rates_2g));
        body += 2 + sizeof(ext_rates_2g);
    }

    /*
     * HT/VHT Capabilities — advertise 802.11n/ac so the AP associates us as a
     * high-throughput station (high MCS rates) and is willing to set up A-MPDU
     * BlockAck aggregation.  Without these IEs the AP treats us as legacy a/g
     * (<=54 Mbps, no aggregation), which is the root cause of the ~13 Mbps cap.
     *
     * We copy directly from the chip's own band capabilities (filled by
     * rtw_init_ht_cap/rtw_init_vht_cap during rtw_register_hw) so we never
     * claim more than the hardware supports.  The 40/80 MHz channel-width bits
     * are cleared because the PHY stays on a 20 MHz channel this pass — wider
     * operation needs HT/VHT Operation parsing + a re-tune (future work).
     */
    enum nl80211_band band =
        (_targetBSS.channel > 14) ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
    struct ieee80211_supported_band *sband =
        (_hw && _hw->wiphy) ? _hw->wiphy->bands[band] : nullptr;

    if (htAllowed() && sband && sband->ht_cap.ht_supported) {
        const struct ieee80211_sta_ht_cap *ht = &sband->ht_cap;
        body[0] = WLAN_EID_HT_CAPABILITY;
        body[1] = 26;
        uint8_t *p = body + 2;
        /* HT Capabilities Info (2 bytes, LE).  Advertise 40 MHz only when we
         * actually operate at >=40 MHz; otherwise clear the width bits to keep
         * the AP at 20 MHz. */
        uint16_t htcap = ht->cap;
        if (_connChanWidth < 40)
            htcap &= ~(uint16_t)(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
                                 IEEE80211_HT_CAP_SGI_40 |
                                 IEEE80211_HT_CAP_DSSSCCK40);
        p[0] = (uint8_t)(htcap & 0xff);
        p[1] = (uint8_t)(htcap >> 8);
        /* A-MPDU Parameters: max-length exponent (bits 1:0) | density (4:2). */
        p[2] = (uint8_t)((ht->ampdu_factor & 0x3) |
                         ((ht->ampdu_density & 0x7) << 2));
        /* Supported MCS Set (16 bytes): rx_mask[10], rx_highest(2),
         * tx_params(1), 3 reserved. */
        memcpy(p + 3, ht->mcs.rx_mask, 10);
        p[13] = (uint8_t)(ht->mcs.rx_highest & 0xff);
        p[14] = (uint8_t)((ht->mcs.rx_highest >> 8) & 0xff);
        p[15] = (uint8_t)(ht->mcs.tx_params & 0xff);
        /* p[16..25]: MCS-set reserved (3) + HT-ext (2) + TxBF (4) + ASEL (1). */
        memset(p + 16, 0, 10);
        body += 2 + 26;
    }

    if (htAllowed() && band == NL80211_BAND_5GHZ &&
        sband && sband->vht_cap.vht_supported) {
        const struct ieee80211_sta_vht_cap *vht = &sband->vht_cap;
        body[0] = WLAN_EID_VHT_CAPABILITY;
        body[1] = 12;
        uint8_t *p = body + 2;
        /* VHT Capabilities Info (4 bytes, LE).  The Supported Channel Width
         * Set subfield (bits 2:3) stays 0 (<=80 MHz capable); actual operation
         * is held to 20 MHz by the HT cap above. */
        uint32_t vcap = vht->cap;
        p[0] = (uint8_t)(vcap & 0xff);
        p[1] = (uint8_t)((vcap >> 8) & 0xff);
        p[2] = (uint8_t)((vcap >> 16) & 0xff);
        p[3] = (uint8_t)((vcap >> 24) & 0xff);
        /* Supported VHT-MCS and NSS Set (8 bytes). */
        uint16_t rxmap = (uint16_t)le32_to_cpu(vht->vht_mcs.rx_mcs_map);
        uint16_t rxhi  = le16_to_cpu(vht->vht_mcs.rx_highest);
        uint16_t txmap = (uint16_t)le32_to_cpu(vht->vht_mcs.tx_mcs_map);
        uint16_t txhi  = le16_to_cpu(vht->vht_mcs.tx_highest);
        p[4] = (uint8_t)(rxmap & 0xff); p[5] = (uint8_t)(rxmap >> 8);
        p[6] = (uint8_t)(rxhi & 0xff);  p[7] = (uint8_t)(rxhi >> 8);
        p[8] = (uint8_t)(txmap & 0xff); p[9] = (uint8_t)(txmap >> 8);
        p[10] = (uint8_t)(txhi & 0xff); p[11] = (uint8_t)(txhi >> 8);
        body += 2 + 12;
    }

    /* WME information element. We later notify rtl8188ee that QoS is enabled, so
     * advertise WME to the AP as well, especially for stricter 5GHz networks. */
    static const uint8_t wme_info[] = {
        0xdd, 0x07, 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00
    };
    memcpy(body, wme_info, sizeof(wme_info));
    body += sizeof(wme_info);

    /* Advertise the cipher choice we actually implement: pairwise CCMP/AES
     * with the AP's selected group cipher.  Mixed TKIP+AES APs often list
     * both pairwise ciphers; copying that raw IE can make the AP pick a path
     * we do not want. */
    if (_wpa2) {
        uint16_t rsn_len = rtl8188eeBuildSelectedRsnIe(body, _targetBSS.group_cipher);
        body += rsn_len;
    }

    *len = (uint32_t)(body - buf);
    return true;
}

/* ------------------------------------------------------------------ */
/*  Disconnect                                                          */
/* ------------------------------------------------------------------ */

IOReturn RTL8188EEIEEE80211::cmdDisconnect()
{
    if (_state == RTL8188EE_STATE_IDLE) return kIOReturnSuccess;
    doDisconnect();
    return kIOReturnSuccess;
}

IOReturn RTL8188EEIEEE80211::cmdPowerOn()
{
    IOReturn ret = powerOn();
    if (ret == kIOReturnSuccess && _state == RTL8188EE_STATE_DISCONNECTING)
        _state = RTL8188EE_STATE_IDLE;
    return ret;
}

IOReturn RTL8188EEIEEE80211::cmdPowerOff()
{
    if (_state == RTL8188EE_STATE_SCANNING)
        abortActiveScan(true);

    if (_state == RTL8188EE_STATE_CONNECTED ||
        _state == RTL8188EE_STATE_AUTHENTICATING ||
        _state == RTL8188EE_STATE_ASSOCIATING ||
        _state == RTL8188EE_STATE_HANDSHAKING)
        doDisconnect();
    else {
        clearKeys();
        releaseSta();
    }

    powerOff();
    _state = RTL8188EE_STATE_IDLE;
    _scanReturnState = RTL8188EE_STATE_IDLE;
    if (_parent)
        _parent->setLinkStatus(kIONetworkLinkValid);
    return kIOReturnSuccess;
}

void RTL8188EEIEEE80211::doDisconnect()
{
    if (!_hw || !_vif) {
        _state = RTL8188EE_STATE_IDLE;
        _scanReturnState = RTL8188EE_STATE_IDLE;
        return;
    }
    clearKeys();

    /* Send deauth frame */
    uint8_t deauth[28] = {};
    struct ieee80211_hdr_3addr *hdr = (struct ieee80211_hdr_3addr *)deauth;
    hdr->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_DEAUTH);
    memcpy(hdr->addr1, _targetBSS.bssid, 6);
    memcpy(hdr->addr2, _macAddr, 6);
    memcpy(hdr->addr3, _targetBSS.bssid, 6);
    uint8_t *body = deauth + sizeof(*hdr);
    body[0] = WLAN_REASON_DEAUTH_LEAVING; body[1] = 0;
    txMgmtFrame(deauth, sizeof(*hdr) + 2);

    /* Notify driver */
    struct ieee80211_bss_conf *bss = &_vif->bss_conf;
    bss->assoc = false;
    if (_hw->ops && _hw->ops->bss_info_changed)
        _hw->ops->bss_info_changed(_hw, _vif, bss, BSS_CHANGED_ASSOC);
    releaseSta();

    _state = RTL8188EE_STATE_IDLE;
    _scanReturnState = RTL8188EE_STATE_IDLE;
    _timer->cancelTimeout();
    if (_parent)
        _parent->setLinkStatus(kIONetworkLinkValid);
}

/* ------------------------------------------------------------------ */
/*  WPA2 4-way handshake                                                */
/* ------------------------------------------------------------------ */

void RTL8188EEIEEE80211::handleEAPOL(const uint8_t *data, uint32_t len)
{
    if (len < 99 || data[1] != 3)
        return;

    uint16_t eapol_body_len = (uint16_t)((data[2] << 8) | data[3]);
    uint32_t eapol_len = 4 + eapol_body_len;
    if (eapol_len > len || eapol_len < 99)
        return;

    uint16_t key_info = (uint16_t)((data[5] << 8) | data[6]);
    bool is_m1 = (key_info & 0x0088) == 0x0088 && !(key_info & 0x0100);
    bool is_m3 = (key_info & 0x01c8) == 0x01c8;
    uint16_t key_data_len = (uint16_t)((data[97] << 8) | data[98]);

    IOLog("rtl8188ee: EAPOL key_info=0x%04x key_data_len=%u M1=%d M3=%d\n",
          key_info, key_data_len, is_m1, is_m3);

    /* Already connected: an EAPOL-Key from the AP here means it is
     * retransmitting part of the 4-way handshake. Observed on hardware:
     * after we go CONNECTED, the AP keeps re-sending a ~193-byte
     * unencrypted M3 every ~3 s, drops our encrypted traffic (DHCP never
     * completes), and finally disassociates with reason 2 -- i.e. it never
     * received (or never accepted) our M4. Previously these frames were
     * not handled at all once CONNECTED.
     *
     * Answer a retransmitted M3 by re-sending M4 WITHOUT reinstalling the
     * PTK/GTK: reinstalling would reset the CCMP packet number, which is
     * the KRACK key-reinstallation flaw. The M3 must carry a valid MIC and
     * a replay counter strictly greater than the last one we accepted
     * (IEEE 802.11 12.7.2); the counter is big-endian, so memcmp orders it.
     * Anything else (e.g. a fresh M1 or a group-key message) is logged
     * only. */
    if (_state == RTL8188EE_STATE_CONNECTED) {
        if (is_m3 && memcmp(data + 9, _replayCtr, 8) > 0 &&
            eapol_mic_ok(_ptk, data, eapol_len)) {
            IOLog("rtl8188ee: [m3retry] AP re-sent M3 while connected - re-sending M4\n");
            memcpy(_replayCtr, data + 9, 8);
            sendEAPOLKey(4, _replayCtr, false, false, true);
        } else {
            IOLog("rtl8188ee: [m3retry] EAPOL while connected ignored "
                  "(M1=%d M3=%d key_info=0x%04x)\n", is_m1, is_m3, key_info);
        }
        return;
    }

    if (is_m1) {
        memcpy(_anonce, data + 17, 32);
        read_random(_snonce, 32);
        derivePTK(_pmk, _anonce, _snonce, _macAddr, _targetBSS.bssid, _ptk);
        memcpy(_replayCtr, data + 9, 8);
        sendEAPOLKey(2, _replayCtr, false, false, true);
        uint64_t d;
        clock_interval_to_deadline(5000, kMillisecondScale, &d);
        _timer->wakeAtTime(d);
    } else if (is_m3) {
        if (!eapol_mic_ok(_ptk, data, eapol_len)) {
            IOLog("rtl8188ee: EAPOL M3 MIC check failed\n");
            return;
        }

        if (99 + key_data_len > eapol_len) {
            IOLog("rtl8188ee: EAPOL M3 key data truncated\n");
            return;
        }

        uint8_t gtk[32] = {};
        uint8_t gtk_len = 0;
        uint8_t gtk_idx = 0;
        const uint8_t *key_data = data + 99;
        uint8_t unwrapped[256] = {};
        uint16_t unwrapped_len = 0;

        if (key_data_len) {
            if (key_info & 0x1000) {
                if (!aes_unwrap_128(_ptk + 16, key_data, key_data_len,
                                    unwrapped, &unwrapped_len)) {
                    IOLog("rtl8188ee: failed to unwrap GTK key data\n");
                    return;
                }
                key_data = unwrapped;
                key_data_len = unwrapped_len;
            }

            if (!extract_gtk_from_kde(key_data, key_data_len,
                                      gtk, &gtk_len, &gtk_idx)) {
                IOLog("rtl8188ee: no GTK KDE found in M3 key data\n");
            }
        }

        memcpy(_replayCtr, data + 9, 8);

        if (!installKey(&_ptkConf, true, 0, WLAN_CIPHER_SUITE_CCMP,
                        _ptk + 32, 16))
            return;
        uint32_t groupCipher = (_targetBSS.group_cipher == WLAN_CIPHER_SUITE_TKIP) ?
            WLAN_CIPHER_SUITE_TKIP : WLAN_CIPHER_SUITE_CCMP;
        if (gtk_len && !installKey(&_gtkConf, false, gtk_idx, groupCipher,
                                   gtk, gtk_len))
            return;

        sendEAPOLKey(4, _replayCtr, false, false, true);
        _state = RTL8188EE_STATE_CONNECTED;
        _timer->cancelTimeout();
        if (_parent)
            _parent->setLinkStatus(kIONetworkLinkActive | kIONetworkLinkValid);
        startTxAggregation();   /* keys are installed — negotiate uplink A-MPDU */
        IOLog("rtl8188ee: WPA2 connected! gtk_len=%u gtk_idx=%u\n", gtk_len, gtk_idx);
    }
}

void RTL8188EEIEEE80211::sendEAPOLKey(int step, const uint8_t *replay_counter,
                                    bool install, bool ack, bool mic)
{
    uint8_t frame[512] = {};
    uint8_t *eth = frame;
    memcpy(eth,     _targetBSS.bssid, 6); /* DA = AP */
    memcpy(eth + 6, _macAddr, 6);          /* SA = us */
    eth[12] = 0x88; eth[13] = 0x8e;        /* EAPOL ethertype */

    uint8_t *eapol = eth + 14;
    eapol[0] = 2;  /* version 2 */
    eapol[1] = 3;  /* EAPOL-Key */

    uint8_t *key = eapol + 4;
    key[0] = 2;  /* key descriptor = RSN */
    uint16_t ki = 0x000A; /* version=2 (HMAC-SHA1/AES), pairwise */
    if (mic)     ki |= 0x0100; /* MIC */
    if (install) ki |= 0x0040; /* Install */
    if (ack)     ki |= 0x0080; /* ACK */
    if (step == 4) ki |= 0x0200; /* Secure (bit 9) */
    key[1] = (uint8_t)(ki >> 8);
    key[2] = (uint8_t)(ki & 0xff);
    key[3] = 0; key[4] = 16; /* key length = 16 (AES-128) */
    memcpy(key + 5, replay_counter, 8);  /* key[5..12]  = Replay Counter */
    memcpy(key + 13, _snonce, 32);       /* key[13..44] = SNonce */
    /* key[45..60] = Key IV (zeros), key[61..68] = RSC (zeros) */
    /* key[69..76] = Reserved (zeros), key[77..92] = MIC (below) */

    uint16_t key_data_len = 0;
    if (step == 2) {
        key_data_len = rtl8188eeBuildSelectedRsnIe(eapol + 99, _targetBSS.group_cipher);
        if (99 + key_data_len > sizeof(frame) - 14)
            key_data_len = 0;
    }

    key[93] = (uint8_t)(key_data_len >> 8);
    key[94] = (uint8_t)(key_data_len & 0xff);

    uint16_t eapol_key_len = (uint16_t)(95 + key_data_len);
    uint32_t eapol_total = 4 + eapol_key_len;
    eapol[2] = (uint8_t)(eapol_key_len >> 8);
    eapol[3] = (uint8_t)(eapol_key_len & 0xff);

    if (mic) {
        /* MIC = first 16 bytes of HMAC-SHA1(KCK, EAPOL frame with MIC zeroed)
         * KCK = _ptk[0..15]. */
        uint8_t mic_buf[20];
        kern_hmac_sha1(_ptk, 16, eapol, eapol_total, mic_buf);
        memcpy(key + 77, mic_buf, 16);
    }

    uint32_t ethlen = 14 + eapol_total;
    mbuf_t m = rtl8188ee_make_packet_mbuf(frame, ethlen);
    if (!m) return;
    txDataFrame(m);
}

/* ------------------------------------------------------------------ */
/*  Frame TX helpers                                                    */
/* ------------------------------------------------------------------ */

bool RTL8188EEIEEE80211::txMgmtFrame(const uint8_t *frame, uint32_t len)
{
    if (!_hw || !_hw->ops || !_hw->ops->tx) return false;

    struct sk_buff *skb = alloc_skb(len + 128, GFP_ATOMIC);
    if (!skb) return false;
    skb_reserve(skb, 128); /* headroom for TX descriptor (48 B) + pkt_offset padding */
    skb_put_data(skb, frame, len);

    struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
    memset(info, 0, sizeof(*info));
    info->flags  = IEEE80211_TX_CTL_FIRST_FRAGMENT | IEEE80211_TX_CTL_NO_ACK;
    info->control.vif = _vif;

    struct ieee80211_tx_control ctrl = { .sta = nullptr };
    _hw->ops->tx(_hw, &ctrl, skb);
    return true;
}

/* ------------------------------------------------------------------ */
/*  A-MPDU BlockAck negotiation                                          */
/*                                                                      */
/*  802.11n/ac throughput depends on A-MPDU aggregation, which requires */
/*  a per-TID BlockAck agreement negotiated over the air with ADDBA     */
/*  action frames (category 3 = BACK).  mac80211 normally does this; we  */
/*  bypass mac80211, so the MLME drives it here:                         */
/*    - TX (uplink) agg: we send an ADDBA Request and, on a successful   */
/*      ADDBA Response, tag our data frames with IEEE80211_TX_CTL_AMPDU. */
/*    - RX (downlink) agg: we answer the AP's ADDBA Request; Realtek HW  */
/*      then auto-generates the RX BlockAck and de-aggregates for us     */
/*      (rtl8188ee's ampdu_action is a no-op for RX_START/STOP).             */
/* ------------------------------------------------------------------ */

void RTL8188EEIEEE80211::sendAddbaRequest(uint8_t tid)
{
    uint8_t f[24 + 9] = {};
    struct ieee80211_hdr_3addr *h = (struct ieee80211_hdr_3addr *)f;
    h->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION);
    h->duration_id   = 0;
    memcpy(h->addr1, _targetBSS.bssid, 6);
    memcpy(h->addr2, _macAddr, 6);
    memcpy(h->addr3, _targetBSS.bssid, 6);
    h->seq_ctrl = cpu_to_le16((uint16_t)(_txSeq++ & 0xFFF) << 4);

    if (++_baDialog == 0) _baDialog = 1;   /* dialog token must be non-zero */

    uint8_t *b = f + 24;
    b[0] = WLAN_CATEGORY_BACK;
    b[1] = WLAN_ACTION_ADDBA_REQ;
    b[2] = _baDialog;
    /* Block Ack Parameter Set: A-MSDU(bit0)=0, policy(bit1)=1 (immediate),
     * TID(bits 2-5), Buffer Size(bits 6-15). */
    uint16_t param = (uint16_t)((1u << 1) |
                                ((unsigned)(tid & 0xf) << 2) |
                                ((unsigned)(_baBufSize & 0x3ff) << 6));
    b[3] = (uint8_t)(param & 0xff);
    b[4] = (uint8_t)(param >> 8);
    b[5] = 0; b[6] = 0;   /* Block Ack Timeout = 0 (no timeout) */
    /* Block Ack Starting Sequence Control: SSN (bits 4-15) = next data SN, so
     * the AP's reorder window aligns with the TID-0 data stream. */
    uint16_t ssc = (uint16_t)((uint16_t)(_dataSeq & 0xFFF) << 4);
    b[7] = (uint8_t)(ssc & 0xff);
    b[8] = (uint8_t)(ssc >> 8);

    txMgmtFrame(f, sizeof(f));
}

void RTL8188EEIEEE80211::sendAddbaResponse(uint8_t tid, uint8_t dialog,
                                       uint16_t req_param, uint16_t ba_timeout,
                                       uint16_t status)
{
    uint8_t f[24 + 9] = {};
    struct ieee80211_hdr_3addr *h = (struct ieee80211_hdr_3addr *)f;
    h->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION);
    h->duration_id   = 0;
    memcpy(h->addr1, _targetBSS.bssid, 6);
    memcpy(h->addr2, _macAddr, 6);
    memcpy(h->addr3, _targetBSS.bssid, 6);
    h->seq_ctrl = cpu_to_le16((uint16_t)(_txSeq++ & 0xFFF) << 4);

    uint8_t *b = f + 24;
    b[0] = WLAN_CATEGORY_BACK;
    b[1] = WLAN_ACTION_ADDBA_RESP;
    b[2] = dialog;
    b[3] = (uint8_t)(status & 0xff); b[4] = (uint8_t)(status >> 8);  /* 0 = success, 37 = declined */
    /* Echo the requester's A-MSDU bit; force immediate policy and our TID. */
    uint16_t param = (uint16_t)((unsigned)(req_param & 0x0001u) |
                                (1u << 1) |
                                ((unsigned)(tid & 0xf) << 2) |
                                ((unsigned)(_baBufSize & 0x3ff) << 6));
    b[5] = (uint8_t)(param & 0xff);
    b[6] = (uint8_t)(param >> 8);
    b[7] = (uint8_t)(ba_timeout & 0xff);
    b[8] = (uint8_t)(ba_timeout >> 8);

    txMgmtFrame(f, sizeof(f));
}

/* HT/VHT and A-MPDU are not used with TKIP.  An AP whose BSS uses TKIP
 * (pairwise or group cipher) operates in a non-HT mode; advertising HT to it
 * stalls the 4-way handshake or draws a deauth.  Open and CCMP links use HT. */
bool RTL8188EEIEEE80211::htAllowed() const
{
    /* TKIP as either the pairwise or group cipher rules out HT (open and CCMP
     * links are fine).  _targetBSS.cipher/group_cipher are 0 for open networks. */
    if (_targetBSS.cipher       == WLAN_CIPHER_SUITE_TKIP) return false;
    if (_targetBSS.group_cipher == WLAN_CIPHER_SUITE_TKIP) return false;
    return true;
}

/* Stability switch: A-MPDU aggregation (both directions) is where the
 * "works for a few seconds then RX stalls under load" problem shows up.
 * With it off, the AP sends ordinary unaggregated frames: a bit slower,
 * but no BlockAck reorder buffer in the path. */
static const bool kDisableAmpdu = true;

void RTL8188EEIEEE80211::startTxAggregation()
{
    if (kDisableAmpdu) return;
    if (_txBaActive) return;
    if (!htAllowed()) return;
    if (!_sta || !_sta->deflink.ht_cap.ht_supported) return;
    IOLog("rtl8188ee: starting TX A-MPDU — sending ADDBA request (tid=%u)\n", _baTid);
    sendAddbaRequest(_baTid);
}

void RTL8188EEIEEE80211::handleBackAction(const uint8_t *b, uint32_t len)
{
    if (len < 2) return;
    switch (b[1]) {   /* BlockAck action field */
    case WLAN_ACTION_ADDBA_REQ: {
        /* AP wants to aggregate downlink traffic to us — accept it and stand
         * up an RX reorder buffer for the TID so we deliver in order. */
        if (len < 9) return;
        uint8_t  dialog    = b[2];
        uint16_t req_param = (uint16_t)(b[3] | (b[4] << 8));
        uint16_t ba_to     = (uint16_t)(b[5] | (b[6] << 8));
        uint16_t ssc       = (uint16_t)(b[7] | (b[8] << 8));
        uint8_t  tid       = (uint8_t)((req_param >> 2) & 0xf);
        uint16_t bufsz     = (uint16_t)((req_param >> 6) & 0x3ff);
        uint16_t ssn       = (uint16_t)(ssc >> 4);
        if (kDisableAmpdu) {
            sendAddbaResponse(tid, dialog, req_param, ba_to, 37);
            IOLog("rtl8188ee: [noampdu] RX ADDBA request (tid=%u) declined\n", tid);
            break;
        }
        rxBaSetup(tid, ssn, bufsz);
        sendAddbaResponse(tid, dialog, req_param, ba_to);
        IOLog("rtl8188ee: RX ADDBA request (tid=%u ssn=%u buf=%u) — accepted, "
              "downlink A-MPDU on\n", tid, ssn, bufsz);
        break;
    }
    case WLAN_ACTION_ADDBA_RESP: {
        /* Response to our TX ADDBA request. */
        if (len < 9) return;
        uint16_t status = (uint16_t)(b[3] | (b[4] << 8));
        uint16_t param  = (uint16_t)(b[5] | (b[6] << 8));
        uint8_t  tid    = (uint8_t)((param >> 2) & 0xf);
        if (status == 0 && tid == _baTid) {
            _txBaActive = true;
            IOLog("rtl8188ee: TX ADDBA accepted (tid=%u) — uplink A-MPDU on\n", tid);
        } else {
            IOLog("rtl8188ee: TX ADDBA rejected status=%u tid=%u\n", status, tid);
        }
        break;
    }
    case WLAN_ACTION_DELBA: {
        if (len < 6) return;
        uint16_t del_param = (uint16_t)(b[2] | (b[3] << 8));
        uint8_t  tid       = (uint8_t)((del_param >> 12) & 0xf);
        bool     initiator = (del_param & (1u << 11)) != 0;
        /* initiator=0: AP is the recipient of the agreement it is tearing down
         * — our uplink TX BA, so stop aggregating.  initiator=1: AP is the
         * originator — its downlink BA, so drop our RX reorder buffer. */
        if (!initiator && tid == _baTid)
            _txBaActive = false;
        if (initiator)
            rxBaTeardown(tid);
        IOLog("rtl8188ee: RX DELBA tid=%u initiator=%d\n", tid, initiator);
        break;
    }
    default:
        break;
    }
}

bool RTL8188EEIEEE80211::txNullFunc(bool powerSave)
{
    if (!_hw || !_hw->ops || !_hw->ops->tx || !_vif || !_sta)
        return false;

    static const uint16_t IEEE80211_STYPE_NULLFUNC = 0x0040;
    struct sk_buff *skb = alloc_skb(24 + 128, GFP_ATOMIC);
    if (!skb) return false;
    skb_reserve(skb, 128);

    struct ieee80211_hdr_3addr *h =
        (struct ieee80211_hdr_3addr *)skb_put(skb, 24);
    uint16_t fc = IEEE80211_FTYPE_DATA | IEEE80211_STYPE_NULLFUNC |
                  IEEE80211_FCTL_TODS;
    if (powerSave)
        fc |= IEEE80211_FCTL_PM;
    h->frame_control = cpu_to_le16(fc);
    h->duration_id   = 0;
    memcpy(h->addr1, _targetBSS.bssid, 6);
    memcpy(h->addr2, _macAddr, 6);
    memcpy(h->addr3, _targetBSS.bssid, 6);
    h->seq_ctrl = cpu_to_le16((uint16_t)(_txSeq++ & 0xFFF) << 4);

    skb_set_queue_mapping(skb, IEEE80211_AC_BE);
    skb->priority = 0;

    struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
    memset(info, 0, sizeof(*info));
    info->flags = IEEE80211_TX_CTL_FIRST_FRAGMENT;
    info->band  = (_targetBSS.channel > 14) ? NL80211_BAND_5GHZ
                                            : NL80211_BAND_2GHZ;
    info->control.vif = _vif;
    info->control.sta = _sta;

    struct ieee80211_tx_control ctrl = { .sta = _sta };
    _hw->ops->tx(_hw, &ctrl, skb);
    return true;
}

bool RTL8188EEIEEE80211::txProbeRequest()
{
    if (!_hw || !_hw->ops || !_hw->ops->tx)
        return false;

    uint8_t frame[128] = {};
    struct ieee80211_hdr_3addr *hdr =
        (struct ieee80211_hdr_3addr *)frame;
    hdr->frame_control =
        cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_PROBE_REQ);
    memset(hdr->addr1, 0xff, 6);
    memcpy(hdr->addr2, _macAddr, 6);
    memset(hdr->addr3, 0xff, 6);
    hdr->seq_ctrl = cpu_to_le16((uint16_t)(_txSeq++ & 0xFFF) << 4);

    uint8_t *body = frame + sizeof(*hdr);
    body[0] = WLAN_EID_SSID;
    body[1] = 0;
    body += 2;

    static const uint8_t rates_2g[] = {
        0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24
    };
    static const uint8_t rates_5g[] = {
        0x8c, 0x12, 0x98, 0x24, 0x30, 0x48, 0x60, 0x6c
    };
    bool is5g = _hw->conf.chandef.chan &&
                _hw->conf.chandef.chan->band == NL80211_BAND_5GHZ;
    const uint8_t *rates = is5g ? rates_5g : rates_2g;
    uint8_t ratesLen = is5g ? sizeof(rates_5g) : sizeof(rates_2g);

    body[0] = WLAN_EID_SUPP_RATES;
    body[1] = ratesLen;
    memcpy(body + 2, rates, ratesLen);
    body += 2 + ratesLen;

    return txMgmtFrame(frame, (uint32_t)(body - frame));
}

bool RTL8188EEIEEE80211::txDataFrame(mbuf_t m)
{
    if (!_hw || !_hw->ops || !_hw->ops->tx || !_vif || !_sta) {
        mbuf_freem(m);
        return false;
    }

    /* The mbuf is an Ethernet frame: [DA(6)][SA(6)][ethertype(2)][payload].
     * The rtl8188ee driver's tx op expects an 802.11 frame, so we must
     * encapsulate: 802.11 data header (24) + LLC/SNAP (8) + IP payload.
     * mac80211 normally does this; we are bypassing mac80211's tx path. */
    size_t total = mbuf_pkthdr_len(m);
    if (total < 14 || total > 2048) { mbuf_freem(m); return false; }
    uint32_t paylen = (uint32_t)total - 14;

    uint8_t eh[14];
    if (mbuf_copydata(m, 0, 14, eh) != 0) { mbuf_freem(m); return false; }
    uint16_t ethertype = (uint16_t)((eh[12] << 8) | eh[13]);
    bool protected_frame = _wpa2 && _ptkConf && ethertype != ETH_P_PAE;

    /* Use a QoS Data frame (24-byte header + 2-byte QoS Control) when HT is in
     * use — A-MPDU/BlockAck is strictly per-TID and a plain Data frame carries
     * no TID.  TKIP links (where HT is disallowed) fall back to a plain non-QoS
     * Data frame, the proven legacy path. */
    bool qos = htAllowed();
    uint32_t hlen = qos ? 26 : 24;
    uint32_t framelen = hlen + (protected_frame ? 8 : 0) + 8 + paylen;
    struct sk_buff *skb = alloc_skb(framelen + 128, GFP_ATOMIC);
    if (!skb) { mbuf_freem(m); return false; }
    skb_reserve(skb, 128);  /* TX descriptor headroom */

    /* 802.11 data header (ToDS: station -> AP) */
    struct ieee80211_hdr_3addr *h =
        (struct ieee80211_hdr_3addr *)skb_put(skb, 24);
    uint16_t fc = IEEE80211_FTYPE_DATA | IEEE80211_FCTL_TODS;
    if (qos)
        fc |= IEEE80211_STYPE_QOS_DATA;
    if (protected_frame)
        fc |= IEEE80211_FCTL_PROTECTED;
    h->frame_control = cpu_to_le16(fc);
    h->duration_id   = 0;
    memcpy(h->addr1, _targetBSS.bssid, 6); /* RA = BSSID (the AP)        */
    memcpy(h->addr2, _macAddr, 6);         /* TA = SA  (us)              */
    memcpy(h->addr3, eh, 6);               /* DA = Ethernet destination  */
    /* Each data frame needs a unique sequence number.  QoS data uses a
     * dedicated per-TID space so the BlockAck window stays gap-free; non-QoS
     * shares the mgmt counter (legacy behaviour).  rtl8188ee uses this header SN
     * for data frames (no hw-assigned SN on the data path). */
    h->seq_ctrl = cpu_to_le16((uint16_t)((qos ? _dataSeq++ : _txSeq++) & 0xFFF) << 4);

    /* QoS Control (2 bytes, LE): TID in bits 0-3 (BE = 0), Normal-Ack, no
     * A-MSDU. */
    if (qos) {
        uint8_t *qosc = skb_put(skb, 2);
        qosc[0] = (uint8_t)(_baTid & IEEE80211_QOS_CTL_TID_MASK);
        qosc[1] = 0;
    }

    if (protected_frame) {
        for (int i = 0; i < 6; i++) {
            if (++_ccmpTxPn[i] != 0)
                break;
        }

        uint8_t *ccmp = skb_put(skb, 8);
        ccmp[0] = _ccmpTxPn[0];
        ccmp[1] = _ccmpTxPn[1];
        ccmp[2] = 0x00;
        ccmp[3] = (uint8_t)(0x20 | (((uint8_t)_ptkConf->keyidx & 0x3) << 6));
        ccmp[4] = _ccmpTxPn[2];
        ccmp[5] = _ccmpTxPn[3];
        ccmp[6] = _ccmpTxPn[4];
        ccmp[7] = _ccmpTxPn[5];
    }

    /* RFC 1042 LLC/SNAP header */
    uint8_t *snap = skb_put(skb, 8);
    snap[0] = 0xAA; snap[1] = 0xAA; snap[2] = 0x03;
    snap[3] = 0x00; snap[4] = 0x00; snap[5] = 0x00;
    snap[6] = (uint8_t)(ethertype >> 8);
    snap[7] = (uint8_t)(ethertype & 0xff);

    /* Payload (IP packet) copied straight from the Ethernet mbuf */
    if (paylen) {
        uint8_t *pay = (uint8_t *)skb_put(skb, paylen);
        if (mbuf_copydata(m, 14, paylen, pay) != 0) {
            kfree_skb(skb);
            mbuf_freem(m);
            return false;
        }
    }

    /* Route to the Best-Effort hardware ring with a BE qsel.  queue_mapping
     * picks the ring (ac_to_hwq[AC_BE] = RTW_TX_QUEUE_BE); priority becomes
     * the TX-desc qsel (TID 0 = BE).  Without this the frame defaults to
     * queue_mapping 0 (AC_VO) and lands in the wrong ring. */
    skb_set_queue_mapping(skb, IEEE80211_AC_BE);
    skb->priority = 0;
    skb->protocol = cpu_to_be16(ethertype);

    struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
    memset(info, 0, sizeof(*info));
    info->flags = IEEE80211_TX_CTL_FIRST_FRAGMENT;
    /* Once the uplink BlockAck agreement is up, mark BE-TID frames for
     * aggregation: rtl8188ee then sets the descriptor's AGG_EN bit and the hardware
     * builds A-MPDUs. (rtw_tx reads this flag directly; the txq/RTW_TXQ_AMPDU
     * path is unused by this port.) */
    if (qos && _txBaActive)
        info->flags |= IEEE80211_TX_CTL_AMPDU;
    info->band  = (_targetBSS.channel > 14) ? NL80211_BAND_5GHZ
                                            : NL80211_BAND_2GHZ;
    info->control.vif = _vif;
    info->control.sta = _sta;
    if (protected_frame)
        info->control.hw_key = _ptkConf;

    struct ieee80211_tx_control ctrl = { .sta = _sta };

    /* TEMPORARY DIAGNOSTIC: "connected but no data flows" investigation
     * (net-not-working session, post-110). Every previous data-plane
     * milestone (auth/assoc/EAPOL) was validated via [authrxdiag]; this
     * is the first look at the actual IP data path itself. Logs
     * unconditionally per outbound data frame -- pings are low-rate
     * (~1/sec) so this can't flood the ring buffer the way earlier
     * unconditional diagnostics could have. Strip once root cause found. */
    if (kVerboseDiag) {
        IOLog("rtl8188ee: [txdatadiag] ethertype=0x%04x qos=%d protected=%d "
              "hw_key=%p cipher=0x%x keyidx=%d framelen=%u paylen=%u "
              "sn=%u dst=%02x:%02x:%02x:%02x:%02x:%02x\n",
              ethertype, qos, protected_frame, (void *)info->control.hw_key,
              _ptkConf ? _ptkConf->cipher : 0, _ptkConf ? _ptkConf->keyidx : -1,
              framelen, paylen, (le16_to_cpu(h->seq_ctrl) >> 4),
              eh[0], eh[1], eh[2], eh[3], eh[4], eh[5]);
    }

    _hw->ops->tx(_hw, &ctrl, skb);
    /* findings.md Section 100: tx_byte_count's RX-side counterpart bug.
     * paylen is the real IP-payload data length (mbuf's 14-byte Ethernet
     * header already excluded above), matching txbytesunicast's real
     * semantic (unicast *data* bytes, not the 802.11/LLC framing this
     * function adds on top). Deliberately not called from
     * txMgmtFrame()/txNullFunc() -- see rtlwifi_add_tx_bytes()'s header
     * comment. */
    rtlwifi_add_tx_bytes(paylen);
    mbuf_freem(m);
    return true;
}

/* ------------------------------------------------------------------ */
/*  mbuf ↔ sk_buff conversion                                           */
/* ------------------------------------------------------------------ */

/*
 * Allocate a packet-header mbuf and copy `len` bytes from `src` into it.
 *
 * IMPORTANT: mbuf_allocpacket() may return a *chain* of mbufs (multiple
 * ~2 KB clusters) for packets larger than one cluster — e.g. A-MSDU
 * aggregated 802.11 data frames, which can be several KB.  In that case
 * mbuf_data(m) points only at the FIRST segment, and writing the whole
 * packet there overflows into adjacent kernel/mbuf-zone memory, corrupting
 * the heap (later manifesting as a GP fault in an unrelated mbuf walk such
 * as sbconcat_mbufs).
 *
 * mbuf_copyback() correctly distributes the data across every segment of
 * the chain and never overflows, so we use it instead of a raw memcpy.
 * mbuf_allocpacket() already sets each segment's length and pkthdr.len, so
 * we must NOT call mbuf_setlen() (which would wrongly set the first
 * segment's length to the whole-packet length).
 */
static mbuf_t rtl8188ee_make_packet_mbuf(const void *src, uint32_t len)
{
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_WAITOK, len, nullptr, &m) != 0)
        return nullptr;
    if (mbuf_copyback(m, 0, len, src, MBUF_WAITOK) != 0) {
        mbuf_freem(m);
        return nullptr;
    }
    /* mbuf_allocpacket does not reliably set pkthdr.len, and depending on the
     * kernel, mbuf_copyback may not either.  Set it explicitly — otherwise
     * ether_input() strips the 14-byte header from a pkthdr.len of 0 and
     * panics with "Failed mbuf validity check: len -14". */
    mbuf_pkthdr_setlen(m, len);
    return m;
}

struct sk_buff *RTL8188EEIEEE80211::mbufToSkb(mbuf_t m)
{
    size_t total = mbuf_pkthdr_len(m);
    struct sk_buff *skb = alloc_skb((uint32_t)(total + 64), GFP_ATOMIC);
    if (!skb) return nullptr;
    skb_reserve(skb, 128); /* headroom for TX descriptor (48 B) + pkt_offset padding */

    /* Copy contiguous mbuf chain data */
    mbuf_t cur = m;
    while (cur) {
        size_t chunk = mbuf_len(cur);
        if (chunk > 0) {
            memcpy(skb_put(skb, (uint32_t)chunk), mbuf_data(cur), chunk);
        }
        cur = mbuf_next(cur);
    }
    return skb;
}

mbuf_t RTL8188EEIEEE80211::skbToMbuf(struct sk_buff *skb)
{
    return rtl8188ee_make_packet_mbuf(skb->data, skb->len);
}

/* ------------------------------------------------------------------ */
/*  Timer (state machine timeout)                                       */
/* ------------------------------------------------------------------ */

void RTL8188EEIEEE80211::timerFired(OSObject *owner, IOTimerEventSource *timer)
{
    RTL8188EEIEEE80211 *self = OSDynamicCast(RTL8188EEIEEE80211, owner);
    if (self) self->onTimer();
}

void RTL8188EEIEEE80211::onTimer()
{
    switch (_state) {
    case RTL8188EE_STATE_SCANNING:
        IOLog("rtl8188ee: scan timeout\n");
        if (_manualScanChannelCount) {
            _manualScanAbort = true;
            break;
        } else if (_hw && _hw->ops && _hw->ops->cancel_hw_scan) {
            _hw->ops->cancel_hw_scan(_hw, _vif);
        }
        {
            RTL8188EEState returnState = _scanReturnState;
            if (returnState == RTL8188EE_STATE_CONNECTED)
                restoreConnectedChannel();
            _state = (returnState == RTL8188EE_STATE_IDLE) ?
                RTL8188EE_STATE_IDLE : returnState;
            _scanReturnState = RTL8188EE_STATE_IDLE;
        }
        break;

    case RTL8188EE_STATE_AUTHENTICATING:
        IOLog("rtl8188ee: auth timeout, retrying\n");
        doAuthenticate();
        break;

    case RTL8188EE_STATE_ASSOCIATING:
        IOLog("rtl8188ee: assoc timeout\n");
        _state = RTL8188EE_STATE_IDLE;
        break;

    case RTL8188EE_STATE_HANDSHAKING:
        IOLog("rtl8188ee: 4-way handshake timeout\n");
        doDisconnect();
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/*  Status queries                                                       */
/* ------------------------------------------------------------------ */

IOReturn RTL8188EEIEEE80211::cmdGetState(struct RTL8188EEStateResult *result)
{
    if (!result) return kIOReturnBadArgument;

    result->state = _state;
    result->rssi = _rssi;
    memcpy(result->ssid, _targetBSS.ssid, sizeof(result->ssid));
    memcpy(result->bssid, _targetBSS.bssid, sizeof(result->bssid));
    result->channel = _targetBSS.channel;
    
    memcpy(result->mac_addr, _macAddr, 6);

    rtlwifi_get_fw_version(&result->fw_version, &result->fw_sub_version);
    /* No rtl8188ee_get_chip_name() call here: wifi.h's struct rtl_priv/rtl_hal/
     * rtl_efuse carry no chip-name string anywhere (confirmed by direct
     * grep of the real vendored header — Bucket E, findings.md Section
     * 81.2/83.2/rtlwifi_compat.h comment above rtlwifi_get_fw_version()).
     * result->chip_name keeps whatever RTL8188EEUserClient.cpp already
     * defaulted it to ("Uninitialized") rather than fabricate a value. */
    rtlwifi_get_stats(&result->tx_byte_count, &result->rx_byte_count);
    result->scan_offload_supported =
        (_hw && _hw->ops && _hw->ops->hw_scan &&
         rtlwifi_hw_scan_supported(_hw)) ? 1 : 0;
    result->powered = _powered ? 1 : 0;

    return kIOReturnSuccess;
}

IOReturn RTL8188EEIEEE80211::cmdGetRSSI(int *rssi)
{
    *rssi = _rssi;
    return kIOReturnSuccess;
}

IOReturn RTL8188EEIEEE80211::cmdGetBSSList(uint8_t *buf, uint32_t *len)
{
    if (!buf || !len) return kIOReturnBadArgument;

    uint32_t max     = *len;
    if (max > 4095) max = 4095;

    if (max < 4) {
        *len = 0;
        return kIOReturnSuccess;
    }
    
    uint32_t written = 4; // reserve first 4 bytes for total length

    IOLockLock(_bssLock);
    for (RTL8188EEBSS *b = _bssList; b; b = b->next) {
        /* Each entry: ssid_len(1), ssid(ssid_len), bssid(6), rssi(2),
         *             channel(1), cipher(4) */
        uint32_t entry_sz = 1 + b->ssid_len + 6 + 2 + 1 + 4;
        if (written + entry_sz > max) {
            IOLog("rtl8188ee: BSS entry skipped (buffer full: written=%u max=%u)\n", written, max);
            break;
        }

        buf[written++] = b->ssid_len;
        memcpy(buf + written, b->ssid, b->ssid_len); written += b->ssid_len;
        memcpy(buf + written, b->bssid, 6);           written += 6;
        buf[written++] = (uint8_t)((b->rssi >> 8) & 0xff);
        buf[written++] = (uint8_t)(b->rssi & 0xff);
        buf[written++] = b->channel;
        memcpy(buf + written, &b->cipher, 4);          written += 4;
    }
    IOLockUnlock(_bssLock);

    /* Write total written bytes into the first 4 bytes */
    uint32_t total = written;
    memcpy(buf, &total, sizeof(total));

    *len = written;
    return kIOReturnSuccess;
}

void RTL8188EEIEEE80211::getMACAddress(uint8_t *mac)
{
    memcpy(mac, _macAddr, 6);
}
