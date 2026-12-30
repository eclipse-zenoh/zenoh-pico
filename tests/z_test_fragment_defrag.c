//
// Copyright (c) 2026 ZettaScale Technology
//
// This program and the accompanying materials are made available under the
// terms of the Eclipse Public License 2.0 which is available at
// http://www.eclipse.org/legal/epl-2.0, or the Apache License, Version 2.0
// which is available at https://www.apache.org/licenses/LICENSE-2.0.
//
// SPDX-License-Identifier: EPL-2.0 OR Apache-2.0
//
// Contributors:
//   ZettaScale Zenoh Team, <zenoh@zettascale.tech>
//

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "utils/assert_helpers.h"
#include "zenoh-pico.h"
#include "zenoh-pico/collections/bytes.h"
#include "zenoh-pico/collections/slice.h"
#include "zenoh-pico/net/primitives.h"
#include "zenoh-pico/net/sample.h"
#include "zenoh-pico/protocol/codec/network.h"
#include "zenoh-pico/protocol/core.h"
#include "zenoh-pico/protocol/definitions/network.h"
#include "zenoh-pico/protocol/definitions/transport.h"
#include "zenoh-pico/protocol/iobuf.h"
#include "zenoh-pico/session/keyexpr.h"
#include "zenoh-pico/session/resource.h"
#include "zenoh-pico/session/session.h"
#include "zenoh-pico/session/subscription.h"
#include "zenoh-pico/session/utils.h"
#include "zenoh-pico/transport/multicast/rx.h"
#include "zenoh-pico/transport/transport.h"
#include "zenoh-pico/transport/unicast/rx.h"
#include "zenoh-pico/transport/utils.h"

#if Z_FEATURE_FRAGMENTATION == 1 && Z_FEATURE_PUBLICATION == 1 && Z_FEATURE_SUBSCRIPTION == 1 && \
    Z_FEATURE_UNICAST_TRANSPORT == 1 && Z_FEATURE_MULTICAST_TRANSPORT == 1

typedef struct {
    uint32_t count;
    size_t last_len;
    uint8_t *last_payload;
} test_rx_state_t;

static void test_rx_state_clear(test_rx_state_t *state) {
    if (state->last_payload != NULL) {
        z_free(state->last_payload);
        state->last_payload = NULL;
    }
    state->last_len = 0;
}

static void test_sample_cb(_z_sample_t *sample, void *arg) {
    test_rx_state_t *state = (test_rx_state_t *)arg;
    state->count++;
    test_rx_state_clear(state);
    size_t len = _z_bytes_len(&sample->payload);
    state->last_len = len;
    if (len > 0) {
        state->last_payload = (uint8_t *)z_malloc(len);
        ASSERT_NOT_NULL(state->last_payload);
        _z_bytes_reader_t reader = _z_bytes_get_reader(&sample->payload);
        size_t read = _z_bytes_reader_read(&reader, state->last_payload, len);
        ASSERT_EQ_U32((uint32_t)read, (uint32_t)len);
    }
}

static size_t encode_push_message(const char *keyexpr_str, const uint8_t *payload_data, size_t payload_len,
                                  z_reliability_t reliability, uint8_t *out_buf, size_t out_cap) {
    _z_wireexpr_t wire = {
        ._id = Z_RESOURCE_ID_NONE,
        ._mapping = _Z_KEYEXPR_MAPPING_LOCAL,
        ._suffix = _z_string_alias_str(keyexpr_str),
    };
    _z_bytes_t payload = _z_bytes_null();
    ASSERT_OK(_z_bytes_from_buf(&payload, payload_data, payload_len));
    _z_encoding_t encoding = _z_encoding_null();
    _z_n_qos_t qos = _z_n_qos_make(false, false, Z_PRIORITY_DEFAULT);
    _z_timestamp_t ts = _z_timestamp_null();
    _z_source_info_t src_info = _z_source_info_null();

    _z_network_message_t n_msg = {0};
    _z_n_msg_make_push_put(&n_msg, &wire, &payload, &encoding, qos, &ts, NULL, reliability, &src_info);

    _z_wbuf_t wbf = _z_wbuf_make(out_cap, false);
    ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(&wbf), (uint32_t)out_cap);
    ASSERT_OK(_z_network_message_encode(&wbf, &n_msg));

    size_t encoded_len = _z_wbuf_len(&wbf);
    ASSERT_TRUE(encoded_len > 2);
    ASSERT_TRUE(encoded_len <= out_cap);

    _z_zbuf_t zbf = _z_wbuf_moved_as_zbuf(&wbf);
    _z_zbuf_read_bytes(&zbf, out_buf, 0, encoded_len);
    _z_zbuf_clear(&zbf);
    _z_bytes_drop(&payload);
    return encoded_len;
}

static size_t encode_push_exact_wire_len(size_t target_wire_len, z_reliability_t reliability,
                                         const uint8_t *payload_buf, size_t *out_payload_len, uint8_t *out_buf,
                                         size_t out_cap) {
    ASSERT_TRUE(target_wire_len > 64);
    size_t payload_len = target_wire_len - 64;
    size_t encoded_len = 0;
    for (int iter = 0; iter < 4; iter++) {
        encoded_len = encode_push_message("test/defrag", payload_buf, payload_len, reliability, out_buf, out_cap);
        if (encoded_len == target_wire_len) {
            break;
        }
        if (encoded_len > target_wire_len) {
            payload_len -= (encoded_len - target_wire_len);
        } else {
            payload_len += (target_wire_len - encoded_len);
        }
    }
    ASSERT_EQ_U32((uint32_t)encoded_len, (uint32_t)target_wire_len);
    *out_payload_len = payload_len;
    return encoded_len;
}

typedef struct {
    _z_session_t *session;
    _z_session_rc_t session_rc;
    _z_declared_keyexpr_t keyexpr;
    _z_subscription_rc_t sub_rc;
    test_rx_state_t rx;
    _z_transport_unicast_t ztu;
    _z_transport_peer_unicast_t peer;
    _z_zint_t next_sn;
} unicast_fixture_t;

static void unicast_fixture_init(unicast_fixture_t *f, uint8_t patch) {
    memset(f, 0, sizeof(*f));
    f->session = (_z_session_t *)z_malloc(sizeof(_z_session_t));
    ASSERT_NOT_NULL(f->session);
    _z_id_t zid;
    _z_session_generate_zid(&zid, Z_ZID_LENGTH);
    ASSERT_OK(_z_session_init(f->session, &zid));
    f->session_rc = _z_session_rc_new(f->session);
    ASSERT_FALSE(_Z_RC_IS_NULL(&f->session_rc));

    _z_declared_keyexpr_t ke_alias = _z_declared_keyexpr_alias_from_str("test/defrag");
    ASSERT_OK(_z_declared_keyexpr_copy(&f->keyexpr, &ke_alias));

    _z_subscription_t sub_entry = {0};
    sub_entry._id = _z_get_entity_id(f->session);
    _z_declared_keyexpr_copy(&sub_entry._key, &f->keyexpr);
    sub_entry._callback = test_sample_cb;
    sub_entry._dropper = NULL;
    sub_entry._arg = &f->rx;
    sub_entry._allowed_origin = Z_LOCALITY_ANY;
    f->sub_rc = _z_register_subscription(f->session, _Z_SUBSCRIBER_KIND_SUBSCRIBER, &sub_entry);
    ASSERT_FALSE(_Z_RC_IS_NULL(&f->sub_rc));

    f->ztu._common._session = _z_session_rc_clone_as_weak(&f->session_rc);
    f->ztu._common._sn_res = _z_sn_max(Z_SN_RESOLUTION);

    f->peer.common._patch = patch;
    f->peer.common._state_reliable = _Z_DBUF_STATE_NULL;
    f->peer.common._state_best_effort = _Z_DBUF_STATE_NULL;
    f->peer.common._dbuf_reliable = _z_wbuf_null();
    f->peer.common._dbuf_best_effort = _z_wbuf_null();
    f->peer._sn_rx_reliable = 0;
    f->peer._sn_rx_best_effort = 0;
    f->next_sn = 1;
}

static void unicast_fixture_cleanup(unicast_fixture_t *f) {
    _z_transport_peer_common_clear(&f->peer.common);
    _z_session_weak_drop(&f->ztu._common._session);
    _z_unregister_subscription(f->session, _Z_SUBSCRIBER_KIND_SUBSCRIBER, &f->sub_rc);
    _z_declared_keyexpr_clear(&f->keyexpr);
    _z_session_rc_drop(&f->session_rc);
    f->session = NULL;
    test_rx_state_clear(&f->rx);
}

static uint8_t *unicast_dbuf_state(unicast_fixture_t *f, z_reliability_t reliability) {
    return (reliability == Z_RELIABILITY_RELIABLE) ? &f->peer.common._state_reliable
                                                   : &f->peer.common._state_best_effort;
}

static _z_wbuf_t *unicast_dbuf(unicast_fixture_t *f, z_reliability_t reliability) {
    return (reliability == Z_RELIABILITY_RELIABLE) ? &f->peer.common._dbuf_reliable : &f->peer.common._dbuf_best_effort;
}

static z_result_t unicast_send_frag(unicast_fixture_t *f, z_reliability_t reliability, const uint8_t *data, size_t len,
                                    bool is_last, bool first, bool drop) {
    _z_slice_t slice = (len > 0) ? _z_slice_alias_buf((uint8_t *)data, len) : _z_slice_null();
    _z_transport_message_t t_msg = _z_t_msg_make_fragment(f->next_sn, slice, reliability, is_last, first, drop);
    f->next_sn = _z_sn_increment(f->ztu._common._sn_res, f->next_sn);
    return _z_unicast_handle_transport_message(&f->ztu, &t_msg, &f->peer);
}

static void unicast_send_valid_multichunk(unicast_fixture_t *f, z_reliability_t reliability, const char *payload_str,
                                          bool with_markers) {
    uint8_t encoded[256];
    const uint8_t *payload_ptr = (const uint8_t *)payload_str;
    size_t payload_len = strlen(payload_str);
    size_t encoded_len =
        encode_push_message("test/defrag", payload_ptr, payload_len, reliability, encoded, sizeof(encoded));
    size_t split = encoded_len / 2;

    uint32_t before = f->rx.count;
    ASSERT_OK(unicast_send_frag(f, reliability, encoded, split, false, with_markers, false));
    ASSERT_EQ_U32(*unicast_dbuf_state(f, reliability), _Z_DBUF_STATE_INIT);
    ASSERT_EQ_U32(f->rx.count, before);

    ASSERT_OK(unicast_send_frag(f, reliability, encoded + split, encoded_len - split, true, false, false));
    ASSERT_EQ_U32(*unicast_dbuf_state(f, reliability), _Z_DBUF_STATE_NULL);
    ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(f, reliability)), 0);
    ASSERT_EQ_U32(f->rx.count, before + 1);
    ASSERT_EQ_U32((uint32_t)f->rx.last_len, (uint32_t)payload_len);
    ASSERT_NOT_NULL(f->rx.last_payload);
    ASSERT_EQ_I32(memcmp(f->rx.last_payload, payload_str, payload_len), 0);
}

static void unicast_send_valid_single_chunk(unicast_fixture_t *f, z_reliability_t reliability, const char *payload_str,
                                            bool with_markers) {
    uint8_t encoded[256];
    const uint8_t *payload_ptr = (const uint8_t *)payload_str;
    size_t payload_len = strlen(payload_str);
    size_t encoded_len =
        encode_push_message("test/defrag", payload_ptr, payload_len, reliability, encoded, sizeof(encoded));

    uint32_t before = f->rx.count;
    ASSERT_OK(unicast_send_frag(f, reliability, encoded, encoded_len, true, with_markers, false));
    ASSERT_EQ_U32(*unicast_dbuf_state(f, reliability), _Z_DBUF_STATE_NULL);
    ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(f, reliability)), 0);
    ASSERT_EQ_U32(f->rx.count, before + 1);
    ASSERT_EQ_U32((uint32_t)f->rx.last_len, (uint32_t)payload_len);
    ASSERT_NOT_NULL(f->rx.last_payload);
    ASSERT_EQ_I32(memcmp(f->rx.last_payload, payload_str, payload_len), 0);
}

static void run_unicast_suite(z_reliability_t reliability) {
    uint8_t *oversized = (uint8_t *)z_malloc(Z_FRAG_MAX_SIZE + 128);
    ASSERT_NOT_NULL(oversized);
    for (size_t i = 0; i < Z_FRAG_MAX_SIZE + 128; i++) {
        oversized[i] = (uint8_t)((i * 31) ^ 0xA5);
    }
    uint8_t *boundary_buf = (uint8_t *)z_malloc(Z_FRAG_MAX_SIZE + 128);
    ASSERT_NOT_NULL(boundary_buf);
    uint8_t small[32];
    memset(small, 0x42, sizeof(small));

    // 1a. Cumulative overflow (chunk 1 fits, chunk 2 overflows) -> drop=1 -> subsequent valid multi-chunk succeeds.
    {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_INIT);

        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE, false, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        ASSERT_OK(unicast_send_frag(&f, reliability, NULL, 0, true, false, true));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        unicast_send_valid_multichunk(&f, reliability, "after-cumul-overflow-drop", true);
        unicast_fixture_cleanup(&f);
    }

    // 1b. First-chunk overflow (first=1, M=1, len > Z_FRAG_MAX_SIZE) -> drop=1 -> next valid multi-chunk succeeds.
    {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        ASSERT_OK(unicast_send_frag(&f, reliability, NULL, 0, false, false, true));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        unicast_send_valid_multichunk(&f, reliability, "after-first-overflow-drop", true);
        unicast_fixture_cleanup(&f);
    }

    // 2. Oversized stream (both cumulative and first-chunk) -> new stream via first=1 without drop succeeds.
    for (int mode = 0; mode < 2; mode++) {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        if (mode == 0) {
            ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        } else {
            ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), false, true, false));
            ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE, false, false, false));
        }
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        unicast_send_valid_multichunk(&f, reliability, "after-overflow-new-first", true);
        unicast_fixture_cleanup(&f);
    }

    // 3. Oversized stream (both first-chunk and cumulative) -> continuation + final non-drop (first=0, M=0)
    //    does NOT deliver truncated garbage AND resets state so next valid stream delivers.
    for (int mode = 0; mode < 2; mode++) {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        if (mode == 0) {
            ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        } else {
            ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), false, true, false));
            ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE, false, false, false));
        }
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        // Continuation chunk (M=1) stays in OVERFLOW
        ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), false, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        ASSERT_EQ_U32(f.rx.count, 0);

        // Final non-drop chunk (M=0) clears OVERFLOW and does NOT deliver
        ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), true, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        unicast_send_valid_multichunk(&f, reliability, "after-overflow-final-chunk", true);
        unicast_fixture_cleanup(&f);
    }

    // 4. Oversized stream -> combined first=1, drop=1 (both M=0 and M=1) resets cleanly;
    //    orphan continuation after drop is ignored.
    for (int is_last = 0; is_last <= 1; is_last++) {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        ASSERT_OK(unicast_send_frag(&f, reliability, NULL, 0, is_last != 0, true, true));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        // Orphan non-first continuation after drop must be ignored cleanly
        ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), true, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32(f.rx.count, 0);

        unicast_send_valid_multichunk(&f, reliability, "after-first-drop-combined", true);
        unicast_fixture_cleanup(&f);
    }

    // 5. Single-chunk oversized fragment (first=1, M=0, len > Z_FRAG_MAX_SIZE) rejected cleanly.
    {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, true, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        unicast_send_valid_multichunk(&f, reliability, "after-single-oversized", true);
        unicast_fixture_cleanup(&f);
    }

    // 6. SN gap after first-chunk overflow:
    //    - non-consecutive first=1 starts new valid stream cleanly
    //    - non-consecutive first=0 clears overflow and drops orphan
    {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        // Skip one SN to simulate dropped fragment
        f.next_sn = _z_sn_increment(f.ztu._common._sn_res, f.next_sn);
        unicast_send_valid_multichunk(&f, reliability, "after-gap-new-first", true);

        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        f.next_sn = _z_sn_increment(f.ztu._common._sn_res, f.next_sn);
        ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), true, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);

        unicast_send_valid_multichunk(&f, reliability, "after-gap-orphan", true);
        unicast_fixture_cleanup(&f);
    }

    // 7. Legacy peer (_Z_NO_PATCH, no fragment markers):
    //    - first-chunk overflow -> final chunk resets cleanly
    //    - first-chunk overflow -> SN gap resets cleanly
    {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_NO_PATCH);

        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), true, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32(f.rx.count, 0);

        unicast_send_valid_multichunk(&f, reliability, "legacy-after-final", false);

        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        f.next_sn = _z_sn_increment(f.ztu._common._sn_res, f.next_sn);
        ASSERT_OK(unicast_send_frag(&f, reliability, small, sizeof(small), false, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);

        unicast_send_valid_multichunk(&f, reliability, "legacy-after-gap", false);
        unicast_fixture_cleanup(&f);
    }

    // 8. Empty first fragment (first=1, M=1, len=0) followed by non-empty final fragment delivers cleanly.
    {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        const char *msg_str = "after-empty-first";
        uint8_t encoded[256];
        size_t payload_len = strlen(msg_str);
        size_t encoded_len = encode_push_message("test/defrag", (const uint8_t *)msg_str, payload_len, reliability,
                                                 encoded, sizeof(encoded));

        ASSERT_OK(unicast_send_frag(&f, reliability, NULL, 0, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_INIT);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_len(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        ASSERT_OK(unicast_send_frag(&f, reliability, encoded, encoded_len, true, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 1);
        ASSERT_EQ_U32((uint32_t)f.rx.last_len, (uint32_t)payload_len);
        ASSERT_NOT_NULL(f.rx.last_payload);
        ASSERT_EQ_I32(memcmp(f.rx.last_payload, msg_str, payload_len), 0);

        unicast_fixture_cleanup(&f);
    }

    // 9. Exact Z_FRAG_MAX_SIZE boundary fit vs Z_FRAG_MAX_SIZE + 1 overflow, plus single-chunk valid recovery.
    {
        unicast_fixture_t f;
        unicast_fixture_init(&f, _Z_CURRENT_PATCH);

        // Exact Z_FRAG_MAX_SIZE wire message split across two chunks must fit and deliver.
        size_t exact_payload_len = 0;
        size_t exact_wire_len = encode_push_exact_wire_len(Z_FRAG_MAX_SIZE, reliability, oversized, &exact_payload_len,
                                                           boundary_buf, Z_FRAG_MAX_SIZE + 128);
        size_t split = exact_wire_len / 2;
        ASSERT_OK(unicast_send_frag(&f, reliability, boundary_buf, split, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_INIT);
        ASSERT_OK(unicast_send_frag(&f, reliability, boundary_buf + split, exact_wire_len - split, true, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 1);
        ASSERT_EQ_U32((uint32_t)f.rx.last_len, (uint32_t)exact_payload_len);
        ASSERT_NOT_NULL(f.rx.last_payload);
        ASSERT_EQ_I32(memcmp(f.rx.last_payload, oversized, exact_payload_len), 0);

        // Z_FRAG_MAX_SIZE + 1 wire message (Z_FRAG_MAX_SIZE + 1-byte trailing chunk) must overflow and drop.
        size_t over_payload_len = 0;
        size_t over_wire_len = encode_push_exact_wire_len(Z_FRAG_MAX_SIZE + 1, reliability, oversized,
                                                          &over_payload_len, boundary_buf, Z_FRAG_MAX_SIZE + 128);
        ASSERT_OK(unicast_send_frag(&f, reliability, boundary_buf, Z_FRAG_MAX_SIZE, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_INIT);
        ASSERT_OK(unicast_send_frag(&f, reliability, boundary_buf + Z_FRAG_MAX_SIZE, over_wire_len - Z_FRAG_MAX_SIZE,
                                    true, false, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(unicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 1);

        // Single-chunk valid fragment (first=1, M=0) recovery directly after overflow without drop.
        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        unicast_send_valid_single_chunk(&f, reliability, "single-valid-after-overflow", true);

        // Single-chunk valid fragment (first=1, M=0) recovery after overflow + drop=1.
        ASSERT_OK(unicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        ASSERT_OK(unicast_send_frag(&f, reliability, NULL, 0, true, false, true));
        ASSERT_EQ_U32(*unicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        unicast_send_valid_single_chunk(&f, reliability, "single-valid-after-drop", true);

        unicast_fixture_cleanup(&f);
    }

    z_free(boundary_buf);
    z_free(oversized);
}

typedef struct {
    _z_session_t *session;
    _z_session_rc_t session_rc;
    _z_declared_keyexpr_t keyexpr;
    _z_subscription_rc_t sub_rc;
    test_rx_state_t rx;
    _z_transport_multicast_t ztm;
    _z_transport_peer_multicast_t *peer;
    uint8_t addr_bytes[6];
    _z_slice_t addr;
    _z_zint_t next_sn;
} multicast_fixture_t;

static void multicast_fixture_init(multicast_fixture_t *f, uint8_t patch) {
    memset(f, 0, sizeof(*f));
    f->session = (_z_session_t *)z_malloc(sizeof(_z_session_t));
    ASSERT_NOT_NULL(f->session);
    _z_id_t zid;
    _z_session_generate_zid(&zid, Z_ZID_LENGTH);
    ASSERT_OK(_z_session_init(f->session, &zid));
    f->session_rc = _z_session_rc_new(f->session);
    ASSERT_FALSE(_Z_RC_IS_NULL(&f->session_rc));

    _z_declared_keyexpr_t ke_alias = _z_declared_keyexpr_alias_from_str("test/defrag");
    ASSERT_OK(_z_declared_keyexpr_copy(&f->keyexpr, &ke_alias));

    _z_subscription_t sub_entry = {0};
    sub_entry._id = _z_get_entity_id(f->session);
    _z_declared_keyexpr_copy(&sub_entry._key, &f->keyexpr);
    sub_entry._callback = test_sample_cb;
    sub_entry._dropper = NULL;
    sub_entry._arg = &f->rx;
    sub_entry._allowed_origin = Z_LOCALITY_ANY;
    f->sub_rc = _z_register_subscription(f->session, _Z_SUBSCRIBER_KIND_SUBSCRIBER, &sub_entry);
    ASSERT_FALSE(_Z_RC_IS_NULL(&f->sub_rc));

    f->ztm._common._session = _z_session_rc_clone_as_weak(&f->session_rc);
    f->ztm._common._sn_res = _z_sn_max(Z_SN_RESOLUTION);
#if Z_FEATURE_MULTI_THREAD == 1
    ASSERT_OK(_z_mutex_rec_init(&f->ztm._common._mutex_peer));
#endif

    f->addr_bytes[0] = 127;
    f->addr_bytes[1] = 0;
    f->addr_bytes[2] = 0;
    f->addr_bytes[3] = 1;
    f->addr_bytes[4] = 0x1D;
    f->addr_bytes[5] = 0x17;
    f->addr = _z_slice_alias_buf(f->addr_bytes, sizeof(f->addr_bytes));

    f->ztm._peers = _z_transport_peer_multicast_slist_push_empty(f->ztm._peers);
    ASSERT_NOT_NULL(f->ztm._peers);
    f->peer = _z_transport_peer_multicast_slist_value(f->ztm._peers);
    memset(f->peer, 0, sizeof(*f->peer));
    f->peer->_remote_addr = _z_slice_duplicate(&f->addr);
    f->peer->_sn_res = _z_sn_max(Z_SN_RESOLUTION);
    f->peer->_sn_rx_sns._val._plain._reliable = 0;
    f->peer->_sn_rx_sns._val._plain._best_effort = 0;
    f->peer->common._patch = patch;
    f->peer->common._state_reliable = _Z_DBUF_STATE_NULL;
    f->peer->common._state_best_effort = _Z_DBUF_STATE_NULL;
    f->peer->common._dbuf_reliable = _z_wbuf_null();
    f->peer->common._dbuf_best_effort = _z_wbuf_null();
    f->next_sn = 1;
}

static void multicast_fixture_cleanup(multicast_fixture_t *f) {
    _z_transport_peer_multicast_slist_free(&f->ztm._peers);
#if Z_FEATURE_MULTI_THREAD == 1
    _z_mutex_rec_drop(&f->ztm._common._mutex_peer);
#endif
    _z_session_weak_drop(&f->ztm._common._session);
    _z_unregister_subscription(f->session, _Z_SUBSCRIBER_KIND_SUBSCRIBER, &f->sub_rc);
    _z_declared_keyexpr_clear(&f->keyexpr);
    _z_session_rc_drop(&f->session_rc);
    f->session = NULL;
    test_rx_state_clear(&f->rx);
}

static uint8_t *multicast_dbuf_state(multicast_fixture_t *f, z_reliability_t reliability) {
    return (reliability == Z_RELIABILITY_RELIABLE) ? &f->peer->common._state_reliable
                                                   : &f->peer->common._state_best_effort;
}

static _z_wbuf_t *multicast_dbuf(multicast_fixture_t *f, z_reliability_t reliability) {
    return (reliability == Z_RELIABILITY_RELIABLE) ? &f->peer->common._dbuf_reliable
                                                   : &f->peer->common._dbuf_best_effort;
}

static z_result_t multicast_send_frag(multicast_fixture_t *f, z_reliability_t reliability, const uint8_t *data,
                                      size_t len, bool is_last, bool first, bool drop) {
    _z_slice_t slice = (len > 0) ? _z_slice_alias_buf((uint8_t *)data, len) : _z_slice_null();
    _z_transport_message_t t_msg = _z_t_msg_make_fragment(f->next_sn, slice, reliability, is_last, first, drop);
    f->next_sn = _z_sn_increment(f->peer->_sn_res, f->next_sn);
    return _z_multicast_handle_transport_message(&f->ztm, &t_msg, &f->addr);
}

static void multicast_send_valid_multichunk(multicast_fixture_t *f, z_reliability_t reliability,
                                            const char *payload_str, bool with_markers) {
    uint8_t encoded[256];
    const uint8_t *payload_ptr = (const uint8_t *)payload_str;
    size_t payload_len = strlen(payload_str);
    size_t encoded_len =
        encode_push_message("test/defrag", payload_ptr, payload_len, reliability, encoded, sizeof(encoded));
    size_t split = encoded_len / 2;

    uint32_t before = f->rx.count;
    ASSERT_OK(multicast_send_frag(f, reliability, encoded, split, false, with_markers, false));
    ASSERT_EQ_U32(*multicast_dbuf_state(f, reliability), _Z_DBUF_STATE_INIT);
    ASSERT_EQ_U32(f->rx.count, before);

    ASSERT_OK(multicast_send_frag(f, reliability, encoded + split, encoded_len - split, true, false, false));
    ASSERT_EQ_U32(*multicast_dbuf_state(f, reliability), _Z_DBUF_STATE_NULL);
    ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(f, reliability)), 0);
    ASSERT_EQ_U32(f->rx.count, before + 1);
    ASSERT_EQ_U32((uint32_t)f->rx.last_len, (uint32_t)payload_len);
    ASSERT_NOT_NULL(f->rx.last_payload);
    ASSERT_EQ_I32(memcmp(f->rx.last_payload, payload_str, payload_len), 0);
}

static void multicast_send_valid_single_chunk(multicast_fixture_t *f, z_reliability_t reliability,
                                              const char *payload_str, bool with_markers) {
    uint8_t encoded[256];
    const uint8_t *payload_ptr = (const uint8_t *)payload_str;
    size_t payload_len = strlen(payload_str);
    size_t encoded_len =
        encode_push_message("test/defrag", payload_ptr, payload_len, reliability, encoded, sizeof(encoded));

    uint32_t before = f->rx.count;
    ASSERT_OK(multicast_send_frag(f, reliability, encoded, encoded_len, true, with_markers, false));
    ASSERT_EQ_U32(*multicast_dbuf_state(f, reliability), _Z_DBUF_STATE_NULL);
    ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(f, reliability)), 0);
    ASSERT_EQ_U32(f->rx.count, before + 1);
    ASSERT_EQ_U32((uint32_t)f->rx.last_len, (uint32_t)payload_len);
    ASSERT_NOT_NULL(f->rx.last_payload);
    ASSERT_EQ_I32(memcmp(f->rx.last_payload, payload_str, payload_len), 0);
}

static void run_multicast_suite(z_reliability_t reliability) {
    uint8_t *oversized = (uint8_t *)z_malloc(Z_FRAG_MAX_SIZE + 128);
    ASSERT_NOT_NULL(oversized);
    for (size_t i = 0; i < Z_FRAG_MAX_SIZE + 128; i++) {
        oversized[i] = (uint8_t)((i * 17) ^ 0x5A);
    }
    uint8_t *boundary_buf = (uint8_t *)z_malloc(Z_FRAG_MAX_SIZE + 128);
    ASSERT_NOT_NULL(boundary_buf);
    uint8_t small[32];
    memset(small, 0x24, sizeof(small));

    // 1. Oversized stream -> drop=1 abort -> subsequent valid multi-chunk succeeds (both cumulative and first-chunk).
    for (int mode = 0; mode < 2; mode++) {
        multicast_fixture_t f;
        multicast_fixture_init(&f, _Z_CURRENT_PATCH);

        if (mode == 0) {
            ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        } else {
            ASSERT_OK(multicast_send_frag(&f, reliability, small, sizeof(small), false, true, false));
            ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE, false, false, false));
        }
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        ASSERT_OK(multicast_send_frag(&f, reliability, NULL, 0, true, false, true));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        multicast_send_valid_multichunk(&f, reliability, "mcast-after-overflow-drop", true);
        multicast_fixture_cleanup(&f);
    }

    // 2. Oversized stream -> new stream via first=1 without drop succeeds.
    for (int mode = 0; mode < 2; mode++) {
        multicast_fixture_t f;
        multicast_fixture_init(&f, _Z_CURRENT_PATCH);

        if (mode == 0) {
            ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        } else {
            ASSERT_OK(multicast_send_frag(&f, reliability, small, sizeof(small), false, true, false));
            ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE, false, false, false));
        }
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        multicast_send_valid_multichunk(&f, reliability, "mcast-after-overflow-first", true);
        multicast_fixture_cleanup(&f);
    }

    // 3. Oversized stream -> continuation + final non-drop chunk (first=0, M=0) resets state cleanly.
    for (int mode = 0; mode < 2; mode++) {
        multicast_fixture_t f;
        multicast_fixture_init(&f, _Z_CURRENT_PATCH);

        if (mode == 0) {
            ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        } else {
            ASSERT_OK(multicast_send_frag(&f, reliability, small, sizeof(small), false, true, false));
            ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE, false, false, false));
        }
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        ASSERT_OK(multicast_send_frag(&f, reliability, small, sizeof(small), false, false, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        ASSERT_EQ_U32(f.rx.count, 0);

        ASSERT_OK(multicast_send_frag(&f, reliability, small, sizeof(small), true, false, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        multicast_send_valid_multichunk(&f, reliability, "mcast-after-overflow-final", true);
        multicast_fixture_cleanup(&f);
    }

    // 4. Oversized stream -> combined first=1, drop=1 resets cleanly.
    {
        multicast_fixture_t f;
        multicast_fixture_init(&f, _Z_CURRENT_PATCH);

        ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);

        ASSERT_OK(multicast_send_frag(&f, reliability, NULL, 0, true, true, true));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        multicast_send_valid_multichunk(&f, reliability, "mcast-after-first-drop", true);
        multicast_fixture_cleanup(&f);
    }

    // 5. Single-chunk oversized fragment (first=1, M=0) rejected cleanly.
    {
        multicast_fixture_t f;
        multicast_fixture_init(&f, _Z_CURRENT_PATCH);

        ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, true, true, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        multicast_send_valid_multichunk(&f, reliability, "mcast-after-single-oversized", true);
        multicast_fixture_cleanup(&f);
    }

    // 6. Legacy multicast peer (_Z_NO_PATCH) recovery after overflow + SN gap.
    {
        multicast_fixture_t f;
        multicast_fixture_init(&f, _Z_NO_PATCH);

        ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, false, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        f.next_sn = _z_sn_increment(f.peer->_sn_res, f.next_sn);
        ASSERT_OK(multicast_send_frag(&f, reliability, small, sizeof(small), false, false, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(&f, reliability)), 0);

        multicast_send_valid_multichunk(&f, reliability, "mcast-legacy-after-gap", false);
        multicast_fixture_cleanup(&f);
    }

    // 7. Empty first fragment (first=1, M=1, len=0) followed by non-empty final fragment delivers cleanly.
    {
        multicast_fixture_t f;
        multicast_fixture_init(&f, _Z_CURRENT_PATCH);

        const char *msg_str = "mcast-after-empty-first";
        uint8_t encoded[256];
        size_t payload_len = strlen(msg_str);
        size_t encoded_len = encode_push_message("test/defrag", (const uint8_t *)msg_str, payload_len, reliability,
                                                 encoded, sizeof(encoded));

        ASSERT_OK(multicast_send_frag(&f, reliability, NULL, 0, false, true, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_INIT);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_len(multicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 0);

        ASSERT_OK(multicast_send_frag(&f, reliability, encoded, encoded_len, true, false, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 1);
        ASSERT_EQ_U32((uint32_t)f.rx.last_len, (uint32_t)payload_len);
        ASSERT_NOT_NULL(f.rx.last_payload);
        ASSERT_EQ_I32(memcmp(f.rx.last_payload, msg_str, payload_len), 0);

        multicast_fixture_cleanup(&f);
    }

    // 8. Exact Z_FRAG_MAX_SIZE boundary fit vs Z_FRAG_MAX_SIZE + 1 overflow, plus single-chunk valid recovery.
    {
        multicast_fixture_t f;
        multicast_fixture_init(&f, _Z_CURRENT_PATCH);

        size_t exact_payload_len = 0;
        size_t exact_wire_len = encode_push_exact_wire_len(Z_FRAG_MAX_SIZE, reliability, oversized, &exact_payload_len,
                                                           boundary_buf, Z_FRAG_MAX_SIZE + 128);
        size_t split = exact_wire_len / 2;
        ASSERT_OK(multicast_send_frag(&f, reliability, boundary_buf, split, false, true, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_INIT);
        ASSERT_OK(
            multicast_send_frag(&f, reliability, boundary_buf + split, exact_wire_len - split, true, false, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 1);
        ASSERT_EQ_U32((uint32_t)f.rx.last_len, (uint32_t)exact_payload_len);
        ASSERT_NOT_NULL(f.rx.last_payload);
        ASSERT_EQ_I32(memcmp(f.rx.last_payload, oversized, exact_payload_len), 0);

        size_t over_payload_len = 0;
        size_t over_wire_len = encode_push_exact_wire_len(Z_FRAG_MAX_SIZE + 1, reliability, oversized,
                                                          &over_payload_len, boundary_buf, Z_FRAG_MAX_SIZE + 128);
        ASSERT_OK(multicast_send_frag(&f, reliability, boundary_buf, Z_FRAG_MAX_SIZE, false, true, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_INIT);
        ASSERT_OK(multicast_send_frag(&f, reliability, boundary_buf + Z_FRAG_MAX_SIZE, over_wire_len - Z_FRAG_MAX_SIZE,
                                      true, false, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        ASSERT_EQ_U32((uint32_t)_z_wbuf_capacity(multicast_dbuf(&f, reliability)), 0);
        ASSERT_EQ_U32(f.rx.count, 1);

        ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        multicast_send_valid_single_chunk(&f, reliability, "mcast-single-valid-after-overflow", true);

        ASSERT_OK(multicast_send_frag(&f, reliability, oversized, Z_FRAG_MAX_SIZE + 1, false, true, false));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_OVERFLOW);
        ASSERT_OK(multicast_send_frag(&f, reliability, NULL, 0, true, false, true));
        ASSERT_EQ_U32(*multicast_dbuf_state(&f, reliability), _Z_DBUF_STATE_NULL);
        multicast_send_valid_single_chunk(&f, reliability, "mcast-single-valid-after-drop", true);

        multicast_fixture_cleanup(&f);
    }

    z_free(boundary_buf);
    z_free(oversized);
}

int main(void) {
    run_unicast_suite(Z_RELIABILITY_RELIABLE);
    run_unicast_suite(Z_RELIABILITY_BEST_EFFORT);
    run_multicast_suite(Z_RELIABILITY_RELIABLE);
    run_multicast_suite(Z_RELIABILITY_BEST_EFFORT);
    printf("z_test_fragment_defrag: all tests passed!\n");
    return 0;
}

#else
int main(void) { return 0; }
#endif
