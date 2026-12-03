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

#ifndef ZENOH_PICO_TRANSPORT_UNICAST_USRPWD_H
#define ZENOH_PICO_TRANSPORT_UNICAST_USRPWD_H

#include "zenoh-pico/collections/slice.h"

z_result_t _z_usrpwd_response(_z_slice_t *response, uint64_t nonce, const char *user, const char *password);

#endif
