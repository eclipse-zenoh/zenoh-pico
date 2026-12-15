// SHA-3 adapted from tiny_sha3 by Markku-Juhani O. Saarinen
// https://github.com/mjosaarinen/tiny_sha3/tree/dcbb3192047c2a721f5f851db591871d428036a9
// SPDX-License-Identifier: MIT
//
// The MIT License (MIT)
//
// Copyright (c) 2015 Markku-Juhani O. Saarinen
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "zenoh-pico/config.h"

#if Z_FEATURE_AUTH_USRPWD == 1 && Z_FEATURE_UNICAST_TRANSPORT == 1

#include "zenoh-pico/transport/unicast/usrpwd.h"

#include <string.h>

#include "zenoh-pico/protocol/codec/core.h"
#include "zenoh-pico/protocol/ext.h"
#include "zenoh-pico/utils/endianness.h"

#define KECCAKF_ROUNDS 24
#define ROTL64(x, y) (((x) << (y)) | ((x) >> (64 - (y))))
#define SHA3_256_SIZE 32
#define SHA3_256_BLOCK_SIZE (200 - 2 * SHA3_256_SIZE)

typedef struct {
    union {
        uint8_t b[200];
        uint64_t q[25];
    } st;
    int pt;
    int rsiz;
    int mdlen;
} sha3_ctx_t;

// Update the state with the Keccak-f permutation.

static void sha3_keccakf(uint64_t st[25])
{
    // constants
    static const uint64_t keccakf_rndc[24] = {
        0x0000000000000001, 0x0000000000008082, 0x800000000000808a,
        0x8000000080008000, 0x000000000000808b, 0x0000000080000001,
        0x8000000080008081, 0x8000000000008009, 0x000000000000008a,
        0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
        0x000000008000808b, 0x800000000000008b, 0x8000000000008089,
        0x8000000000008003, 0x8000000000008002, 0x8000000000000080,
        0x000000000000800a, 0x800000008000000a, 0x8000000080008081,
        0x8000000000008080, 0x0000000080000001, 0x8000000080008008
    };
    static const int keccakf_rotc[24] = {
        1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
        27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44
    };
    static const int keccakf_piln[24] = {
        10, 7,  11, 17, 18, 3, 5,  16, 8,  21, 24, 4,
        15, 23, 19, 13, 12, 2, 20, 14, 22, 9,  6,  1
    };

    // variables
    int i, j, r;
    uint64_t t, bc[5];

#if defined(ZENOH_ENDIANNNESS_BIG)
    uint8_t *v;

    // endianess conversion. this is redundant on little-endian targets
    for (i = 0; i < 25; i++) {
        v = (uint8_t *) &st[i];
        st[i] = ((uint64_t) v[0])     | (((uint64_t) v[1]) << 8) |
            (((uint64_t) v[2]) << 16) | (((uint64_t) v[3]) << 24) |
            (((uint64_t) v[4]) << 32) | (((uint64_t) v[5]) << 40) |
            (((uint64_t) v[6]) << 48) | (((uint64_t) v[7]) << 56);
    }
#endif

    // actual iteration
    for (r = 0; r < KECCAKF_ROUNDS; r++) {

        // Theta
        for (i = 0; i < 5; i++)
            bc[i] = st[i] ^ st[i + 5] ^ st[i + 10] ^ st[i + 15] ^ st[i + 20];

        for (i = 0; i < 5; i++) {
            t = bc[(i + 4) % 5] ^ ROTL64(bc[(i + 1) % 5], 1);
            for (j = 0; j < 25; j += 5)
                st[j + i] ^= t;
        }

        // Rho Pi
        t = st[1];
        for (i = 0; i < 24; i++) {
            j = keccakf_piln[i];
            bc[0] = st[j];
            st[j] = ROTL64(t, keccakf_rotc[i]);
            t = bc[0];
        }

        //  Chi
        for (j = 0; j < 25; j += 5) {
            for (i = 0; i < 5; i++)
                bc[i] = st[j + i];
            for (i = 0; i < 5; i++)
                st[j + i] ^= (~bc[(i + 1) % 5]) & bc[(i + 2) % 5];
        }

        //  Iota
        st[0] ^= keccakf_rndc[r];
    }

#if defined(ZENOH_ENDIANNNESS_BIG)
    // endianess conversion. this is redundant on little-endian targets
    for (i = 0; i < 25; i++) {
        v = (uint8_t *) &st[i];
        t = st[i];
        v[0] = t & 0xFF;
        v[1] = (t >> 8) & 0xFF;
        v[2] = (t >> 16) & 0xFF;
        v[3] = (t >> 24) & 0xFF;
        v[4] = (t >> 32) & 0xFF;
        v[5] = (t >> 40) & 0xFF;
        v[6] = (t >> 48) & 0xFF;
        v[7] = (t >> 56) & 0xFF;
    }
#endif
}

// Initialize the context for SHA3

static void sha3_init(sha3_ctx_t *c, int mdlen)
{
    int i;

    for (i = 0; i < 25; i++)
        c->st.q[i] = 0;
    c->mdlen = mdlen;
    c->rsiz = 200 - 2 * mdlen;
    c->pt = 0;

}

// update state with more data

static void sha3_update(sha3_ctx_t *c, const void *data, size_t len)
{
    size_t i;
    int j;

    j = c->pt;
    for (i = 0; i < len; i++) {
        c->st.b[j++] ^= ((const uint8_t *) data)[i];
        if (j >= c->rsiz) {
            sha3_keccakf(c->st.q);
            j = 0;
        }
    }
    c->pt = j;

}

// finalize and output a hash

static void sha3_final(void *md, sha3_ctx_t *c)
{
    int i;

    c->st.b[c->pt] ^= 0x06;
    c->st.b[c->rsiz - 1] ^= 0x80;
    sha3_keccakf(c->st.q);

    for (i = 0; i < c->mdlen; i++) {
        ((uint8_t *) md)[i] = c->st.b[i];
    }

}

// Zenoh keys HMAC-SHA3-256 with the little-endian nonce and hashes the password as the message.
static void _z_usrpwd_digest(uint8_t digest[SHA3_256_SIZE], uint64_t nonce, const char *password) {
    uint8_t key[sizeof(nonce)];
    _z_le_store64(nonce, key);
    uint8_t pad[SHA3_256_BLOCK_SIZE];
    memset(pad, 0x36, sizeof(pad));
    for (size_t i = 0; i < sizeof(key); ++i) {
        pad[i] ^= key[i];
    }

    sha3_ctx_t ctx;
    sha3_init(&ctx, SHA3_256_SIZE);
    sha3_update(&ctx, pad, sizeof(pad));
    sha3_update(&ctx, password, strlen(password));
    sha3_final(digest, &ctx);

    memset(pad, 0x5c, sizeof(pad));
    for (size_t i = 0; i < sizeof(key); ++i) {
        pad[i] ^= key[i];
    }
    sha3_init(&ctx, SHA3_256_SIZE);
    sha3_update(&ctx, pad, sizeof(pad));
    sha3_update(&ctx, digest, SHA3_256_SIZE);
    sha3_final(digest, &ctx);
}

z_result_t _z_usrpwd_response(_z_slice_t *response, uint64_t nonce, const char *user, const char *password) {
    size_t user_len = strlen(user);
    // The full handshake message must fit in a Zenoh transport batch.
    if (user_len > UINT16_MAX) {
        return _Z_ERR_CONFIG_INVALID_VALUE;
    }
    size_t body_len = _z_zint_len(user_len) + user_len + 1 + SHA3_256_SIZE;
    _Z_RETURN_IF_ERR(_z_slice_init(response, 1 + _z_zint_len(body_len) + body_len));

    uint8_t *dst = (uint8_t *)response->start;
    *dst++ = _Z_MSG_EXT_ID_USRPWD | _Z_MSG_EXT_ENC_ZBUF;
    dst += _z_zint64_encode_buf(dst, body_len);
    dst += _z_zint64_encode_buf(dst, user_len);
    memcpy(dst, user, user_len);
    dst += user_len;
    *dst++ = SHA3_256_SIZE;
    _z_usrpwd_digest(dst, nonce, password);
    return _Z_RES_OK;
}

#endif
