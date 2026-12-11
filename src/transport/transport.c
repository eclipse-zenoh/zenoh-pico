//
// Copyright (c) 2022 ZettaScale Technology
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

#include "zenoh-pico/transport/multicast/transport.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "zenoh-pico/config.h"
#include "zenoh-pico/protocol/core.h"
#include "zenoh-pico/transport/transport.h"
#include "zenoh-pico/transport/unicast/transport.h"
#include "zenoh-pico/utils/logging.h"
#include "zenoh-pico/utils/sleep.h"

size_t _z_transport_get_peers_count(_z_transport_t *zt) {
    _z_transport_common_t *ztc = _z_transport_common_storage(zt);
    if (_z_transport_tx_kind(ztc) == _Z_TX_NONE || _z_transport_peer_mutex_lock(ztc) != _Z_RES_OK) {
        return 0;
    }
    size_t count = 0;
    switch (_z_transport_tx_kind(ztc)) {
        case _Z_TX_UNICAST_CLIENT:
        case _Z_TX_UNICAST_PEER:
            count = _z_transport_peer_unicast_slist_len(zt->_transport._unicast._peers);
            break;
        case _Z_TX_MULTICAST:
        case _Z_TX_RAWETH:
            count = _z_transport_peer_multicast_slist_len(zt->_transport._multicast._peers);
            break;
        default:
            break;
    }
    _z_transport_peer_mutex_unlock(ztc);
    return count;
}

_z_transport_common_t *_z_transport_get_common(_z_transport_t *zt) {
    switch (zt->_type) {
        case _Z_TRANSPORT_UNICAST_TYPE:
            return &zt->_transport._unicast._common;
        case _Z_TRANSPORT_MULTICAST_TYPE:
            return &zt->_transport._multicast._common;
        case _Z_TRANSPORT_RAWETH_TYPE:
            return &zt->_transport._raweth._common;
        default:
            _Z_DEBUG("None transport, it should never happens");
            return NULL;
    }
}

z_result_t _z_send_close(_z_transport_t *zt, uint8_t reason, bool link_only) {
    z_result_t ret = _Z_RES_OK;
    // Call transport function
    switch (zt->_type) {
        case _Z_TRANSPORT_UNICAST_TYPE:
            ret = _z_unicast_send_close(&zt->_transport._unicast, reason, link_only);
            break;
        case _Z_TRANSPORT_MULTICAST_TYPE:
        case _Z_TRANSPORT_RAWETH_TYPE:
            ret = _z_multicast_send_close(&zt->_transport._multicast, reason, link_only);
            break;
        default:
            _Z_ERROR_LOG(_Z_ERR_TRANSPORT_NOT_AVAILABLE);
            ret = _Z_ERR_TRANSPORT_NOT_AVAILABLE;
            break;
    }
    return ret;
}

z_result_t _z_transport_close(_z_transport_t *zt, uint8_t reason) { return _z_send_close(zt, reason, false); }

z_result_t _z_transport_init(_z_transport_t *zt) {
    memset(zt, 0, sizeof(*zt));
    zt->_type = _Z_TRANSPORT_NONE;
    _z_transport_common_t *ztc = _z_transport_common_storage(zt);
    _z_atomic_size_init(&ztc->_tx_kind, _Z_TX_NONE);
#if Z_FEATURE_MULTI_THREAD == 1
    _Z_RETURN_IF_ERR(_z_mutex_init(&ztc->_mutex_tx));
    _Z_CLEAN_RETURN_IF_ERR(_z_mutex_rec_init(&ztc->_mutex_peer), _z_mutex_drop(&ztc->_mutex_tx));
#endif
    return _Z_RES_OK;
}

void _z_transport_publish(_z_transport_t *zt, z_whatami_t mode) {
    _z_tx_kind_t kind;
    switch (zt->_type) {
        case _Z_TRANSPORT_UNICAST_TYPE:
            kind = mode == Z_WHATAMI_CLIENT ? _Z_TX_UNICAST_CLIENT : _Z_TX_UNICAST_PEER;
            break;
        case _Z_TRANSPORT_MULTICAST_TYPE:
            kind = _Z_TX_MULTICAST;
            break;
        case _Z_TRANSPORT_RAWETH_TYPE:
            kind = _Z_TX_RAWETH;
            break;
        default:
            kind = _Z_TX_NONE;
            break;
    }
    _z_atomic_size_store(&_z_transport_common_storage(zt)->_tx_kind, kind, _z_memory_order_release);
}

void _z_transport_clear(_z_transport_t *zt) {
    switch (zt->_type) {
        case _Z_TRANSPORT_UNICAST_TYPE:
            _z_unicast_transport_clear(&zt->_transport._unicast);
            break;
        case _Z_TRANSPORT_MULTICAST_TYPE:
        case _Z_TRANSPORT_RAWETH_TYPE:
            _z_multicast_transport_clear(&zt->_transport._multicast);
            break;
        default:
            return;
    }
    _z_transport_get_common(zt)->_state = _Z_TRANSPORT_STATE_CLOSED;
    _z_transport_set_type(zt, _Z_TRANSPORT_NONE);
}

void _z_transport_destroy(_z_transport_t *zt) {
    _z_transport_clear(zt);
#if Z_FEATURE_MULTI_THREAD == 1
    _z_transport_common_t *ztc = _z_transport_common_storage(zt);
    _z_mutex_rec_drop(&ztc->_mutex_peer);
    _z_mutex_drop(&ztc->_mutex_tx);
#endif
}

void _z_transport_free(_z_transport_t **zt) {
    _z_transport_t *ptr = *zt;
    if (ptr == NULL) {
        return;
    }
    // Clear and free transport
    _z_transport_destroy(ptr);
    z_free(ptr);
    *zt = NULL;
}

#if Z_FEATURE_BATCHING == 1
z_result_t _z_transport_start_batching(_z_session_t *session) {
    _z_transport_common_t *ztc = _z_transport_common_storage(&session->_tp);
    _Z_RETURN_IF_ERR(_z_transport_tx_mutex_lock(ztc, true));
    z_result_t ret = _z_session_is_closed(session) ? _Z_ERR_SESSION_CLOSED : _z_transport_tx_check_ready(ztc);
    if (ret == _Z_RES_OK) {
        if (ztc->_batch_state == _Z_BATCHING_ACTIVE) {
            ret = _Z_ERR_GENERIC;
        } else {
            ztc->_batch_count = 0;
            ztc->_batch_state = _Z_BATCHING_ACTIVE;
        }
    }
    _z_transport_tx_mutex_unlock(ztc);
    return ret;
}
#endif

_z_pending_peers_t _z_pending_peers_null(void) {
    _z_pending_peers_t pending_peers;

    pending_peers._peers = _z_pending_peer_svec_null();
    pending_peers._timeout_ms = 0;
    pending_peers._start = (z_clock_t){0};
    pending_peers._sleep_ms = _Z_SLEEP_BACKOFF_MIN_MS;

    return pending_peers;
}

z_result_t _z_pending_peers_copy_from_locators(_z_pending_peers_t *pending_peers, const _z_string_svec_t *locators) {
    if ((pending_peers == NULL) || (locators == NULL)) {
        return _Z_ERR_GENERIC;
    }

    _z_pending_peers_clear(pending_peers);

    size_t len = _z_string_svec_len(locators);
    if (len == 0) {
        return _Z_RES_OK;
    }

    pending_peers->_peers = _z_pending_peer_svec_make(len);
    if (pending_peers->_peers._val == NULL) {
        return _Z_ERR_SYSTEM_OUT_OF_MEMORY;
    }

    for (size_t i = 0; i < len; i++) {
        _z_pending_peer_t peer = {0};
        peer._state = _Z_PENDING_PEER_STATE_PENDING;
        _z_string_t *locator = _z_string_svec_get(locators, i);
        z_result_t ret = _z_string_copy(&peer._locator, locator);
        if (ret == _Z_RES_OK) {
            ret = _z_pending_peer_svec_append(&pending_peers->_peers, &peer, false);
        }
        if (ret != _Z_RES_OK) {
            _z_pending_peer_clear(&peer);
            _z_pending_peers_clear(pending_peers);
            return ret;
        }
    }

    return _Z_RES_OK;
}

bool _z_pending_peers_has_pending(const _z_pending_peers_t *pending_peers) {
    if (pending_peers == NULL) {
        return false;
    }

    size_t len = _z_pending_peer_svec_len(&pending_peers->_peers);
    for (size_t i = 0; i < len; i++) {
        const _z_pending_peer_t *peer = _z_pending_peer_svec_get(&pending_peers->_peers, i);
        if (peer->_state == _Z_PENDING_PEER_STATE_PENDING) {
            return true;
        }
    }

    return false;
}

void _z_pending_peers_clear(_z_pending_peers_t *pending_peers) {
    if (pending_peers == NULL) {
        return;
    }

    _z_pending_peer_svec_clear(&pending_peers->_peers);
    *pending_peers = _z_pending_peers_null();
}

void _z_pending_peers_move(_z_pending_peers_t *dst, _z_pending_peers_t *src) {
    if ((dst == NULL) || (src == NULL) || (dst == src)) {
        return;
    }

    _z_pending_peers_clear(dst);

    *dst = *src;
    *src = _z_pending_peers_null();
}
