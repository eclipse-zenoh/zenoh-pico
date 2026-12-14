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

#include <assert.h>

#include "utils/assert_helpers.h"
#include "zenoh-pico.h"

#if Z_FEATURE_BATCHING == 1

#if Z_FEATURE_MULTI_THREAD == 1 && Z_FEATURE_PUBLICATION == 1
#define BATCH_TEST_KEY "test/batch"

static void put_sample_with_congestion_control(const z_loaned_session_t *session,
                                               z_congestion_control_t congestion_control) {
    z_view_keyexpr_t key;
    z_owned_bytes_t bytes;
    z_put_options_t options;
    z_put_options_default(&options);
    options.congestion_control = congestion_control;
    ASSERT_OK(z_view_keyexpr_from_str(&key, BATCH_TEST_KEY));
    ASSERT_OK(ze_serialize_uint8(&bytes, 42));
    ASSERT_OK(z_put(session, z_loan(key), z_move(bytes), &options));
}

static void *put_sample(void *arg) {
    put_sample_with_congestion_control(arg, Z_CONGESTION_CONTROL_DROP);
    return NULL;
}

static void test_concurrent_put_during_batch(z_loaned_session_t *session) {
    // Stop the session executor so keep-alives cannot compete with DROP writes
    ASSERT_OK(zp_stop_read_task(session));
    ASSERT_OK(zp_batch_start(session));
    put_sample(session);
    ASSERT_OK(zp_batch_flush(session));

    z_owned_task_t writer;
    ASSERT_OK(z_task_init(&writer, NULL, put_sample, session));
    ASSERT_OK(z_task_join(z_task_move(&writer)));

    ASSERT_OK(zp_batch_stop(session));
    ASSERT_OK(z_task_init(&writer, NULL, put_sample, session));
    ASSERT_OK(z_task_join(z_task_move(&writer)));
}
#endif

void test_batching_while_connected(void) {
    printf("test_batching_while_connected\n");
    z_owned_session_t s1, s2;
    z_owned_config_t c1, c2;
    z_config_default(&c1);
    z_config_default(&c2);

    ASSERT_OK(z_open(&s1, z_move(c1), NULL));
    ASSERT_OK(z_open(&s2, z_move(c2), NULL));

    z_sleep_ms(1000);  // Wait for connection to establish

    ASSERT_OK(zp_batch_start(z_loan_mut(s2)));
    ASSERT_OK(zp_batch_flush(z_loan_mut(s2)));
    ASSERT_OK(zp_batch_stop(z_loan_mut(s2)));

#if Z_FEATURE_MULTI_THREAD == 1 && Z_FEATURE_PUBLICATION == 1
    test_concurrent_put_during_batch(z_loan_mut(s2));
#endif
    z_session_drop(z_session_move(&s1));
    z_session_drop(z_session_move(&s2));
}

// A local TCP listener needs a running executor to accept the client.
#if Z_FEATURE_MULTI_THREAD == 1 && Z_FEATURE_UNICAST_TRANSPORT == 1 && Z_FEATURE_UNICAST_PEER == 1 && \
    Z_FEATURE_LINK_TCP == 1
static void open_listener(z_owned_session_t *listener) {
    z_owned_config_t config;
    ASSERT_OK(z_config_default(&config));
    ASSERT_OK(zp_config_insert(z_loan_mut(config), Z_CONFIG_MODE_KEY, "peer"));
    ASSERT_OK(zp_config_insert(z_loan_mut(config), Z_CONFIG_LISTEN_KEY, "tcp/127.0.0.1:12345"));
    ASSERT_OK(z_open(listener, z_move(config), NULL));
}

static void open_client(z_owned_session_t *session, const z_open_options_t *opts) {
    z_owned_config_t config;
    ASSERT_OK(z_config_default(&config));
    ASSERT_OK(zp_config_insert(z_loan_mut(config), Z_CONFIG_MODE_KEY, "client"));
    ASSERT_OK(zp_config_insert(z_loan_mut(config), Z_CONFIG_CONNECT_KEY, "tcp/127.0.0.1:12345"));
    ASSERT_OK(z_open(session, z_move(config), opts));
}

#if Z_FEATURE_PUBLICATION == 1 && Z_FEATURE_SUBSCRIPTION == 1
static void expect_byte(const z_owned_fifo_handler_sample_t *samples, uint8_t value) {
    z_owned_sample_t sample;
    z_result_t ret;
    z_clock_t start = z_clock_now();
    while ((ret = z_try_recv(z_loan(*samples), &sample)) == Z_CHANNEL_NODATA && z_clock_elapsed_ms(&start) < 5000) {
        z_sleep_ms(10);
    }
    ASSERT_OK(ret);
    uint8_t received;
    ASSERT_OK(ze_deserialize_uint8(z_sample_payload(z_loan(sample)), &received));
    ASSERT_EQ_U32(received, value);
    z_drop(z_move(sample));
}

static void open_batch_subscriber(z_owned_session_t *client, const z_loaned_keyexpr_t *key,
                                  z_owned_fifo_handler_sample_t *samples) {
    z_open_options_t opts;
    z_open_options_default(&opts);
    opts.auto_start_read_task = false;
    open_client(client, &opts);
    z_owned_closure_sample_t closure;
    ASSERT_OK(z_fifo_channel_sample_new(&closure, samples, 2));
    ASSERT_OK(z_declare_background_subscriber(z_loan(*client), key, z_move(closure), NULL));
    ASSERT_OK(zp_start_read_task(z_loan_mut(*client), NULL));
}

static void test_peer_joins_during_batch(void) {
    printf("test_peer_joins_during_batch\n");
    z_owned_session_t listener, clients[2];
    z_owned_fifo_handler_sample_t samples[2];
    z_view_keyexpr_t key;
    z_owned_keyexpr_t declared_key;
    open_listener(&listener);
    ASSERT_OK(z_view_keyexpr_from_str(&key, BATCH_TEST_KEY));
    ASSERT_OK(z_declare_keyexpr(z_loan(listener), &declared_key, z_loan(key)));

    open_batch_subscriber(&clients[0], z_loan(key), &samples[0]);
    // Stopping the listener waits for the current accept and declaration replay to finish
    ASSERT_OK(zp_stop_read_task(z_loan_mut(listener)));
    ASSERT_OK(zp_batch_start(z_loan(listener)));
    put_sample_with_congestion_control(z_loan(listener), Z_CONGESTION_CONTROL_BLOCK);
    ASSERT_OK(zp_start_read_task(z_loan_mut(listener), NULL));
    open_batch_subscriber(&clients[1], z_loan(key), &samples[1]);
    ASSERT_OK(zp_stop_read_task(z_loan_mut(listener)));
    expect_byte(&samples[0], 42);
    ASSERT_ERR(zp_batch_start(z_loan(listener)), _Z_ERR_GENERIC);
    z_owned_bytes_t bytes;
    ASSERT_OK(ze_serialize_uint8(&bytes, 2));
    ASSERT_OK(z_put(z_loan(listener), z_loan(declared_key), z_move(bytes), NULL));
    ASSERT_OK(zp_batch_stop(z_loan(listener)));
    for (size_t i = 0; i < 2; ++i) {
        expect_byte(&samples[i], 2);
        z_drop(z_move(clients[i]));
        z_drop(z_move(samples[i]));
    }
    z_drop(z_move(declared_key));
    z_drop(z_move(listener));
}
#endif

#if Z_FEATURE_AUTO_RECONNECT == 1 && Z_FEATURE_PUBLICATION == 1 && Z_FEATURE_SUBSCRIPTION == 1
static void test_batch_delivery_after_reopen(z_loaned_session_t *client) {
    z_owned_session_t listener;
    open_listener(&listener);
    z_view_keyexpr_t key;
    ASSERT_OK(z_view_keyexpr_from_str(&key, BATCH_TEST_KEY));
    z_owned_closure_sample_t closure;
    z_owned_fifo_handler_sample_t samples;
    ASSERT_OK(z_fifo_channel_sample_new(&closure, &samples, 1));
    ASSERT_OK(z_declare_background_subscriber(z_loan(listener), z_loan(key), z_move(closure), NULL));

    z_clock_t start = z_clock_now();
    z_result_t ret;
    while ((ret = zp_batch_start(client)) == _Z_ERR_TRANSPORT_NOT_AVAILABLE && z_clock_elapsed_ms(&start) < 10000) {
        z_sleep_ms(10);
    }
    ASSERT_OK(ret);
    put_sample_with_congestion_control(client, Z_CONGESTION_CONTROL_BLOCK);
    ASSERT_OK(zp_batch_flush(client));
    ASSERT_OK(zp_batch_stop(client));

    expect_byte(&samples, 42);
    z_drop(z_move(listener));
    z_drop(z_move(samples));
}
#endif

void test_batching_after_disconnection(void) {
    printf("test_batching_after_disconnection\n");
    z_owned_session_t s1, s2;
    open_listener(&s1);
    open_client(&s2, NULL);
#if Z_FEATURE_PUBLICATION == 1
    test_concurrent_put_during_batch(z_loan_mut(s1));
#endif
    z_session_drop(z_session_move(&s1));

    z_clock_t start = z_clock_now();
    z_result_t ret;
    while ((ret = zp_batch_flush(z_loan_mut(s2))) == Z_OK && z_clock_elapsed_ms(&start) < 10000) {
        z_sleep_ms(10);
    }
    ASSERT_ERR(ret, _Z_ERR_TRANSPORT_NOT_AVAILABLE);
    ASSERT_ERR(zp_batch_start(z_loan_mut(s2)), _Z_ERR_TRANSPORT_NOT_AVAILABLE);
    ASSERT_ERR(zp_batch_stop(z_loan_mut(s2)), _Z_ERR_TRANSPORT_NOT_AVAILABLE);

#if Z_FEATURE_AUTO_RECONNECT == 1 && Z_FEATURE_PUBLICATION == 1 && Z_FEATURE_SUBSCRIPTION == 1
    test_batch_delivery_after_reopen(z_loan_mut(s2));
#endif
    z_session_drop(z_session_move(&s2));
}
#endif

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    test_batching_while_connected();
#if Z_FEATURE_MULTI_THREAD == 1 && Z_FEATURE_UNICAST_TRANSPORT == 1 && Z_FEATURE_UNICAST_PEER == 1 && \
    Z_FEATURE_LINK_TCP == 1
    test_batching_after_disconnection();
#if Z_FEATURE_PUBLICATION == 1 && Z_FEATURE_SUBSCRIPTION == 1
    test_peer_joins_during_batch();
#endif
#endif

    return 0;
}

#else

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    printf("Missing config token to build this test. This test requires: Z_FEATURE_BATCHING\n");
    return 0;
}

#endif  // Z_FEATURE_BATCHING == 1
