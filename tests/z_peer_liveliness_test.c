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

#undef NDEBUG
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "zenoh-pico.h"
#include "zenoh-pico/net/liveliness.h"
#include "zenoh-pico/net/session.h"
#include "zenoh-pico/protocol/core.h"
#include "zenoh-pico/session/keyexpr.h"
#include "zenoh-pico/session/liveliness.h"
#include "zenoh-pico/session/resource.h"
#include "zenoh-pico/session/subscription.h"
#include "zenoh-pico/session/utils.h"
#include "zenoh-pico/transport/transport.h"
#include "zenoh-pico/transport/unicast/lease.h"

#if Z_FEATURE_LIVELINESS == 1 && Z_FEATURE_SUBSCRIPTION == 1

typedef struct {
    atomic_int put_a;
    atomic_int put_a2;
    atomic_int put_b;
    atomic_int put_shared;
    atomic_int del_a;
    atomic_int del_a2;
    atomic_int del_b;
    atomic_int del_shared;
    atomic_int total_put;
    atomic_int total_del;
} liveliness_counts_t;

static void record_key_event(liveliness_counts_t *counts, z_sample_kind_t kind, const char *data, size_t len) {
    if (kind == Z_SAMPLE_KIND_PUT) {
        atomic_fetch_add(&counts->total_put, 1);
        if (len == 7 && memcmp(data, "robot/a", 7) == 0) {
            atomic_fetch_add(&counts->put_a, 1);
        } else if (len == 8 && memcmp(data, "robot/a2", 8) == 0) {
            atomic_fetch_add(&counts->put_a2, 1);
        } else if (len == 7 && memcmp(data, "robot/b", 7) == 0) {
            atomic_fetch_add(&counts->put_b, 1);
        } else if (len == 12 && memcmp(data, "robot/shared", 12) == 0) {
            atomic_fetch_add(&counts->put_shared, 1);
        }
    } else if (kind == Z_SAMPLE_KIND_DELETE) {
        atomic_fetch_add(&counts->total_del, 1);
        if (len == 7 && memcmp(data, "robot/a", 7) == 0) {
            atomic_fetch_add(&counts->del_a, 1);
        } else if (len == 8 && memcmp(data, "robot/a2", 8) == 0) {
            atomic_fetch_add(&counts->del_a2, 1);
        } else if (len == 7 && memcmp(data, "robot/b", 7) == 0) {
            atomic_fetch_add(&counts->del_b, 1);
        } else if (len == 12 && memcmp(data, "robot/shared", 12) == 0) {
            atomic_fetch_add(&counts->del_shared, 1);
        }
    }
}

static void internal_liveliness_cb(_z_sample_t *sample, void *arg) {
    liveliness_counts_t *counts = (liveliness_counts_t *)arg;
    const _z_string_t *ke = &sample->keyexpr._inner._keyexpr;
    record_key_event(counts, sample->kind, _z_string_data(ke), _z_string_len(ke));
}

static _z_subscription_rc_t register_unit_liveliness_sub(_z_session_t *zn, const char *ke_str,
                                                         liveliness_counts_t *counts) {
    _z_subscription_t s = {0};
    s._id = _z_get_entity_id(zn);
    s._callback = internal_liveliness_cb;
    s._dropper = NULL;
    s._arg = counts;
    s._allowed_origin = z_locality_default();
    assert(_z_declared_keyexpr_from_substr(&s._key, ke_str, strlen(ke_str)) == _Z_RES_OK);
    assert(_z_sync_group_create_notifier(&zn->_callback_drop_sync_group, &s._session_callback_drop_notifier) ==
           _Z_RES_OK);

    _z_subscription_rc_t sub_rc = _z_register_subscription(zn, _Z_SUBSCRIBER_KIND_LIVELINESS_SUBSCRIBER, &s);
    assert(!_Z_RC_IS_NULL(&sub_rc));
    return sub_rc;
}

static void check_unit_history(_z_session_t *zn, const char *ke_str, liveliness_counts_t *out_counts) {
    memset(out_counts, 0, sizeof(*out_counts));
    _z_subscription_t s = {0};
    s._id = _z_get_entity_id(zn);
    s._callback = internal_liveliness_cb;
    s._dropper = NULL;
    s._arg = out_counts;
    s._allowed_origin = z_locality_default();
    assert(_z_declared_keyexpr_from_substr(&s._key, ke_str, strlen(ke_str)) == _Z_RES_OK);
    assert(_z_liveliness_subscription_trigger_history(zn, &s) == _Z_RES_OK);
    _z_subscription_clear(&s);
}

static z_result_t declare_remote_token(_z_session_t *zn, _z_transport_peer_common_t *peer, uint32_t id,
                                       const char *ke_str) {
    _z_wireexpr_t wire = _z_wireexpr_null();
    wire._suffix = _z_string_alias_str(ke_str);
    _z_timestamp_t ts = _z_timestamp_null();
    return _z_liveliness_process_remote_token_declare(zn, id, &wire, &ts, peer);
}

static z_result_t undeclare_remote_token(_z_session_t *zn, _z_transport_peer_common_t *peer, uint32_t id) {
    _z_timestamp_t ts = _z_timestamp_null();
    return _z_liveliness_process_remote_token_undeclare(zn, id, &ts, peer);
}

static void test_unit_per_peer_id_isolation_and_explicit_undeclare(void) {
    _z_session_t zn = {0};
    _z_id_t zid = _z_id_empty();
    assert(_z_session_init(&zn, &zid) == _Z_RES_OK);
    zn._mode = Z_WHATAMI_PEER;

    liveliness_counts_t live = {0};
    _z_subscription_rc_t sub = register_unit_liveliness_sub(&zn, "robot/**", &live);

    _z_transport_peer_common_t peer_a = {0};
    _z_transport_peer_common_t peer_b = {0};

    // Colliding wire ID 0 from two different peers on distinct keyexprs must both succeed and deliver PUT
    assert(declare_remote_token(&zn, &peer_a, 0, "robot/a") == _Z_RES_OK);
    assert(declare_remote_token(&zn, &peer_b, 0, "robot/b") == _Z_RES_OK);
    assert(atomic_load(&live.put_a) == 1);
    assert(atomic_load(&live.put_b) == 1);
    assert(atomic_load(&live.total_put) == 2);

    // Same-peer duplicate id with equal keyexpr is a no-op; mismatched keyexpr fails
    assert(declare_remote_token(&zn, &peer_a, 0, "robot/a") == _Z_RES_OK);
    assert(atomic_load(&live.put_a) == 1);
    assert(declare_remote_token(&zn, &peer_a, 0, "robot/other") == _Z_ERR_KEYEXPR_NOT_MATCH);

    // Explicit undeclare of id 0 from Peer A must remove ONLY Peer A's token
    assert(undeclare_remote_token(&zn, &peer_a, 0) == _Z_RES_OK);
    assert(atomic_load(&live.del_a) == 1);
    assert(atomic_load(&live.del_b) == 0);

    // Late history subscriber must see only Peer B's token
    liveliness_counts_t hist = {0};
    check_unit_history(&zn, "robot/**", &hist);
    assert(atomic_load(&hist.put_a) == 0);
    assert(atomic_load(&hist.put_b) == 1);
    assert(atomic_load(&hist.total_put) == 1);

    // Explicit undeclare of id 0 from Peer B removes Peer B's token
    assert(undeclare_remote_token(&zn, &peer_b, 0) == _Z_RES_OK);
    assert(atomic_load(&live.del_b) == 1);
    check_unit_history(&zn, "robot/**", &hist);
    assert(atomic_load(&hist.total_put) == 0);

    _z_unregister_subscription(&zn, _Z_SUBSCRIBER_KIND_LIVELINESS_SUBSCRIBER, &sub);
    _z_session_clear(&zn);
}

static void test_unit_peer_disconnect_cleanup_and_history(void) {
    _z_session_t zn = {0};
    _z_id_t zid = _z_id_empty();
    assert(_z_session_init(&zn, &zid) == _Z_RES_OK);
    zn._mode = Z_WHATAMI_PEER;

    liveliness_counts_t live = {0};
    _z_subscription_rc_t sub = register_unit_liveliness_sub(&zn, "robot/**", &live);

    _z_transport_peer_common_t peer_a = {0};
    _z_transport_peer_common_t peer_b = {0};

    assert(declare_remote_token(&zn, &peer_a, 0, "robot/a") == _Z_RES_OK);
    assert(declare_remote_token(&zn, &peer_a, 1, "robot/a2") == _Z_RES_OK);
    assert(declare_remote_token(&zn, &peer_b, 0, "robot/b") == _Z_RES_OK);
    assert(atomic_load(&live.put_a) == 1);
    assert(atomic_load(&live.put_a2) == 1);
    assert(atomic_load(&live.put_b) == 1);

    // Disconnecting Peer A cleans up all of Peer A's tokens and leaves Peer B intact
    assert(_z_liveliness_peer_disconnected(&zn, &peer_a) == _Z_RES_OK);
    assert(atomic_load(&live.del_a) == 1);
    assert(atomic_load(&live.del_a2) == 1);
    assert(atomic_load(&live.del_b) == 0);

    // Repeated disconnect for Peer A must not emit duplicate DELETEs
    assert(_z_liveliness_peer_disconnected(&zn, &peer_a) == _Z_RES_OK);
    assert(atomic_load(&live.del_a) == 1);
    assert(atomic_load(&live.del_a2) == 1);

    // Late history subscriber must see only Peer B's live token
    liveliness_counts_t hist = {0};
    check_unit_history(&zn, "robot/**", &hist);
    assert(atomic_load(&hist.put_a) == 0);
    assert(atomic_load(&hist.put_a2) == 0);
    assert(atomic_load(&hist.put_b) == 1);
    assert(atomic_load(&hist.total_put) == 1);

    // Disconnecting Peer B removes its token and leaves history empty
    assert(_z_liveliness_peer_disconnected(&zn, &peer_b) == _Z_RES_OK);
    assert(atomic_load(&live.del_b) == 1);
    check_unit_history(&zn, "robot/**", &hist);
    assert(atomic_load(&hist.total_put) == 0);

    _z_unregister_subscription(&zn, _Z_SUBSCRIBER_KIND_LIVELINESS_SUBSCRIBER, &sub);
    _z_session_clear(&zn);
}

static void test_unit_shared_keyexpr_across_peers(void) {
    _z_session_t zn = {0};
    _z_id_t zid = _z_id_empty();
    assert(_z_session_init(&zn, &zid) == _Z_RES_OK);
    zn._mode = Z_WHATAMI_PEER;

    liveliness_counts_t live = {0};
    _z_subscription_rc_t sub = register_unit_liveliness_sub(&zn, "robot/**", &live);

    _z_transport_peer_common_t peer_a = {0};
    _z_transport_peer_common_t peer_b = {0};

    // First peer declaring shared keyexpr emits PUT once
    assert(declare_remote_token(&zn, &peer_a, 0, "robot/shared") == _Z_RES_OK);
    assert(atomic_load(&live.put_shared) == 1);

    // Second peer declaring same keyexpr does not emit duplicate PUT
    assert(declare_remote_token(&zn, &peer_b, 0, "robot/shared") == _Z_RES_OK);
    assert(atomic_load(&live.put_shared) == 1);

    // History deduplicates shared keyexpr
    liveliness_counts_t hist = {0};
    check_unit_history(&zn, "robot/**", &hist);
    assert(atomic_load(&hist.put_shared) == 1);
    assert(atomic_load(&hist.total_put) == 1);

    // Peer A disconnects while Peer B still holds robot/shared: NO premature DELETE
    assert(_z_liveliness_peer_disconnected(&zn, &peer_a) == _Z_RES_OK);
    assert(atomic_load(&live.del_shared) == 0);
    check_unit_history(&zn, "robot/**", &hist);
    assert(atomic_load(&hist.put_shared) == 1);
    assert(atomic_load(&hist.total_put) == 1);

    // Peer A re-declares and explicitly undeclares while Peer B still holds it: still NO DELETE
    assert(declare_remote_token(&zn, &peer_a, 0, "robot/shared") == _Z_RES_OK);
    assert(atomic_load(&live.put_shared) == 1);
    assert(undeclare_remote_token(&zn, &peer_a, 0) == _Z_RES_OK);
    assert(atomic_load(&live.del_shared) == 0);

    // Last live peer (Peer B) disconnects: DELETE emitted once and history is empty
    assert(_z_liveliness_peer_disconnected(&zn, &peer_b) == _Z_RES_OK);
    assert(atomic_load(&live.del_shared) == 1);
    check_unit_history(&zn, "robot/**", &hist);
    assert(atomic_load(&hist.total_put) == 0);

    _z_unregister_subscription(&zn, _Z_SUBSCRIBER_KIND_LIVELINESS_SUBSCRIBER, &sub);
    _z_session_clear(&zn);
}

static void test_unit_client_mode_undeclare_all(void) {
    _z_session_t zn = {0};
    _z_id_t zid = _z_id_empty();
    assert(_z_session_init(&zn, &zid) == _Z_RES_OK);
    zn._mode = Z_WHATAMI_CLIENT;

    liveliness_counts_t live = {0};
    _z_subscription_rc_t sub = register_unit_liveliness_sub(&zn, "robot/**", &live);

    _z_transport_peer_common_t router = {0};
    assert(declare_remote_token(&zn, &router, 0, "robot/a") == _Z_RES_OK);
    assert(declare_remote_token(&zn, &router, 1, "robot/b") == _Z_RES_OK);
    assert(declare_remote_token(&zn, &router, 2, "robot/b") == _Z_RES_OK);
    assert(atomic_load(&live.put_a) == 1);
    assert(atomic_load(&live.put_b) == 1);

    // Router disconnect clears all tokens and emits DELETE once per unique keyexpr
    assert(_z_liveliness_subscription_undeclare_all(&zn) == _Z_RES_OK);
    assert(atomic_load(&live.del_a) == 1);
    assert(atomic_load(&live.del_b) == 1);
    assert(atomic_load(&live.total_del) == 2);

    // Repeated call is a safe no-op
    assert(_z_liveliness_subscription_undeclare_all(&zn) == _Z_RES_OK);
    assert(atomic_load(&live.total_del) == 2);

    liveliness_counts_t hist = {0};
    check_unit_history(&zn, "robot/**", &hist);
    assert(atomic_load(&hist.total_put) == 0);

    _z_unregister_subscription(&zn, _Z_SUBSCRIBER_KIND_LIVELINESS_SUBSCRIBER, &sub);
    _z_session_clear(&zn);
}

#if Z_FEATURE_UNICAST_TRANSPORT == 1 && Z_FEATURE_UNICAST_PEER == 1 && Z_FEATURE_LINK_TCP == 1 && \
    Z_FEATURE_MULTI_THREAD == 1 && Z_FEATURE_INTEREST == 1

#define PEER_LIVELINESS_TEST_LOCATOR "tcp/127.0.0.1:18141"
#define PEER_LIVELINESS_LEASE_LOCATOR "tcp/127.0.0.1:18142"

static void api_liveliness_cb(z_loaned_sample_t *sample, void *arg) {
    liveliness_counts_t *counts = (liveliness_counts_t *)arg;
    z_view_string_t ks;
    z_keyexpr_as_view_string(z_sample_keyexpr(sample), &ks);
    record_key_event(counts, z_sample_kind(sample), z_string_data(z_view_string_loan(&ks)),
                     z_string_len(z_view_string_loan(&ks)));
}

static bool wait_for_atomic_eq(const atomic_int *val, int expected, uint32_t timeout_ms) {
    uint32_t elapsed = 0;
    while (elapsed < timeout_ms) {
        if (atomic_load(val) == expected) {
            return true;
        }
        z_sleep_ms(10);
        elapsed += 10;
    }
    return atomic_load(val) == expected;
}

static void check_api_history(const z_loaned_session_t *session, const z_loaned_keyexpr_t *ke,
                              liveliness_counts_t *out_counts) {
    memset(out_counts, 0, sizeof(*out_counts));
    z_owned_closure_sample_t closure;
    assert(z_closure_sample(&closure, api_liveliness_cb, NULL, out_counts) == Z_OK);
    z_liveliness_subscriber_options_t opts;
    z_liveliness_subscriber_options_default(&opts);
    opts.history = true;
    z_owned_subscriber_t sub;
    assert(z_liveliness_declare_subscriber(session, &sub, ke, z_move(closure), &opts) == Z_OK);
    z_drop(z_move(sub));
}

static void test_tcp_peer_liveliness_isolation_and_disconnect(void) {
    z_owned_config_t cfg_m, cfg_a, cfg_b;
    assert(z_config_default(&cfg_m) == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_m), Z_CONFIG_MODE_KEY, "peer") == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_m), Z_CONFIG_LISTEN_KEY, PEER_LIVELINESS_TEST_LOCATOR) == Z_OK);

    z_owned_session_t sess_m, sess_a, sess_b;
    assert(z_open(&sess_m, z_move(cfg_m), NULL) == Z_OK);
    z_sleep_ms(100);

    z_view_keyexpr_t ke_sub, ke_a, ke_a2, ke_b, ke_shared;
    assert(z_view_keyexpr_from_str(&ke_sub, "robot/**") == Z_OK);
    assert(z_view_keyexpr_from_str(&ke_a, "robot/a") == Z_OK);
    assert(z_view_keyexpr_from_str(&ke_a2, "robot/a2") == Z_OK);
    assert(z_view_keyexpr_from_str(&ke_b, "robot/b") == Z_OK);
    assert(z_view_keyexpr_from_str(&ke_shared, "robot/shared") == Z_OK);

    liveliness_counts_t live = {0};
    z_owned_closure_sample_t live_cl;
    assert(z_closure_sample(&live_cl, api_liveliness_cb, NULL, &live) == Z_OK);
    z_owned_subscriber_t live_sub;
    assert(z_liveliness_declare_subscriber(z_loan(sess_m), &live_sub, z_loan(ke_sub), z_move(live_cl), NULL) == Z_OK);

    assert(z_config_default(&cfg_a) == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_a), Z_CONFIG_MODE_KEY, "peer") == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_a), Z_CONFIG_CONNECT_KEY, PEER_LIVELINESS_TEST_LOCATOR) == Z_OK);
    assert(z_open(&sess_a, z_move(cfg_a), NULL) == Z_OK);

    assert(z_config_default(&cfg_b) == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_b), Z_CONFIG_MODE_KEY, "peer") == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_b), Z_CONFIG_CONNECT_KEY, PEER_LIVELINESS_TEST_LOCATOR) == Z_OK);
    assert(z_open(&sess_b, z_move(cfg_b), NULL) == Z_OK);

    // Wait briefly for both connections to be accepted and registered
    z_sleep_ms(150);

    // Both peers declare tokens starting at the same entity ID (1, then 2)
    z_owned_liveliness_token_t tok_a, tok_a_shared, tok_a2, tok_b, tok_b_shared;
    assert(z_liveliness_declare_token(z_loan(sess_a), &tok_a, z_loan(ke_a), NULL) == Z_OK);
    assert(wait_for_atomic_eq(&live.put_a, 1, 2000));

    assert(z_liveliness_declare_token(z_loan(sess_b), &tok_b, z_loan(ke_b), NULL) == Z_OK);
    assert(wait_for_atomic_eq(&live.put_b, 1, 2000));

    assert(z_liveliness_declare_token(z_loan(sess_a), &tok_a_shared, z_loan(ke_shared), NULL) == Z_OK);
    assert(wait_for_atomic_eq(&live.put_shared, 1, 2000));

    assert(z_liveliness_declare_token(z_loan(sess_b), &tok_b_shared, z_loan(ke_shared), NULL) == Z_OK);
    assert(z_liveliness_declare_token(z_loan(sess_a), &tok_a2, z_loan(ke_a2), NULL) == Z_OK);
    assert(wait_for_atomic_eq(&live.put_a2, 1, 2000));

    // Shared keyexpr must not have produced a duplicate PUT
    assert(atomic_load(&live.put_shared) == 1);

    // Peer A explicitly undeclares robot/a (id=1); Peer B's robot/b (also id=1) must stay alive
    assert(z_liveliness_undeclare_token(z_move(tok_a)) == Z_OK);
    assert(wait_for_atomic_eq(&live.del_a, 1, 2000));
    assert(atomic_load(&live.del_b) == 0);

    // Drop Peer A without undeclaring robot/a2 or robot/shared
    z_drop(z_move(sess_a));
    assert(wait_for_atomic_eq(&live.del_a2, 1, 2000));
    // Give any unexpected DELETE a moment to arrive if broken
    z_sleep_ms(100);
    assert(atomic_load(&live.del_shared) == 0);
    assert(atomic_load(&live.del_b) == 0);

    // Late history subscriber must see ONLY robot/b and robot/shared (once each), 0 stale robot/a*
    liveliness_counts_t hist = {0};
    check_api_history(z_loan(sess_m), z_loan(ke_sub), &hist);
    assert(atomic_load(&hist.put_a) == 0);
    assert(atomic_load(&hist.put_a2) == 0);
    assert(atomic_load(&hist.put_b) == 1);
    assert(atomic_load(&hist.put_shared) == 1);
    assert(atomic_load(&hist.total_put) == 2);

    // Drop Peer B without undeclaring robot/b or robot/shared
    z_drop(z_move(sess_b));
    assert(wait_for_atomic_eq(&live.del_b, 1, 2000));
    assert(wait_for_atomic_eq(&live.del_shared, 1, 2000));

    // Late history subscriber must now see 0 tokens
    check_api_history(z_loan(sess_m), z_loan(ke_sub), &hist);
    assert(atomic_load(&hist.total_put) == 0);

    // Clean up remaining local token handles (sessions already closed) and monitor session
    z_drop(z_move(tok_a_shared));
    z_drop(z_move(tok_a2));
    z_drop(z_move(tok_b));
    z_drop(z_move(tok_b_shared));
    z_drop(z_move(live_sub));
    z_drop(z_move(sess_m));
}

static void test_tcp_peer_liveliness_lease_expiry(void) {
    z_owned_config_t cfg_m, cfg_a;
    assert(z_config_default(&cfg_m) == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_m), Z_CONFIG_MODE_KEY, "peer") == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_m), Z_CONFIG_LISTEN_KEY, PEER_LIVELINESS_LEASE_LOCATOR) == Z_OK);

    z_owned_session_t sess_m, sess_a;
    assert(z_open(&sess_m, z_move(cfg_m), NULL) == Z_OK);
    z_sleep_ms(100);

    z_view_keyexpr_t ke_sub, ke_a;
    assert(z_view_keyexpr_from_str(&ke_sub, "robot/**") == Z_OK);
    assert(z_view_keyexpr_from_str(&ke_a, "robot/a") == Z_OK);

    liveliness_counts_t live = {0};
    z_owned_closure_sample_t live_cl;
    assert(z_closure_sample(&live_cl, api_liveliness_cb, NULL, &live) == Z_OK);
    z_owned_subscriber_t live_sub;
    assert(z_liveliness_declare_subscriber(z_loan(sess_m), &live_sub, z_loan(ke_sub), z_move(live_cl), NULL) == Z_OK);

    assert(z_config_default(&cfg_a) == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_a), Z_CONFIG_MODE_KEY, "peer") == Z_OK);
    assert(zp_config_insert(z_loan_mut(cfg_a), Z_CONFIG_CONNECT_KEY, PEER_LIVELINESS_LEASE_LOCATOR) == Z_OK);
    assert(z_open(&sess_a, z_move(cfg_a), NULL) == Z_OK);
    z_sleep_ms(150);

    z_owned_liveliness_token_t tok_a;
    assert(z_liveliness_declare_token(z_loan(sess_a), &tok_a, z_loan(ke_a), NULL) == Z_OK);
    assert(wait_for_atomic_eq(&live.put_a, 1, 2000));

    // Stop the monitor's background executor before mutating transport state and invoking the lease task directly
    _z_session_t *zn_m = _Z_RC_IN_VAL(z_loan(sess_m));
    assert(_z_runtime_stop(&zn_m->_runtime) == _Z_RES_OK);
    _z_transport_unicast_t *ztu = &zn_m->_tp._transport._unicast;
    _z_transport_peer_mutex_lock(&ztu->_common);
    _z_transport_peer_unicast_slist_t *it = ztu->_peers;
    assert(it != NULL);
    while (it != NULL) {
        _z_transport_peer_unicast_slist_value(it)->common._received = false;
        it = _z_transport_peer_unicast_slist_next(it);
    }
    _z_transport_peer_mutex_unlock(&ztu->_common);

    (void)_zp_unicast_lease_task_fn(ztu, NULL);
    assert(atomic_load(&live.del_a) == 1);

    liveliness_counts_t hist = {0};
    check_api_history(z_loan(sess_m), z_loan(ke_sub), &hist);
    assert(atomic_load(&hist.total_put) == 0);

    z_drop(z_move(tok_a));
    z_drop(z_move(sess_a));
    z_drop(z_move(live_sub));
    z_drop(z_move(sess_m));
}
#endif

int main(void) {
    test_unit_per_peer_id_isolation_and_explicit_undeclare();
    test_unit_peer_disconnect_cleanup_and_history();
    test_unit_shared_keyexpr_across_peers();
    test_unit_client_mode_undeclare_all();
#if Z_FEATURE_UNICAST_TRANSPORT == 1 && Z_FEATURE_UNICAST_PEER == 1 && Z_FEATURE_LINK_TCP == 1 && \
    Z_FEATURE_MULTI_THREAD == 1 && Z_FEATURE_INTEREST == 1
    test_tcp_peer_liveliness_isolation_and_disconnect();
    test_tcp_peer_liveliness_lease_expiry();
#endif
    return 0;
}

#else
int main(void) {
    printf("This test requires: Z_FEATURE_LIVELINESS and Z_FEATURE_SUBSCRIPTION.\n");
    return 0;
}
#endif
