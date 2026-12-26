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

#include "zenoh-pico/config.h"
#include "zenoh-pico/link/transport/udp_multicast.h"

#if defined(ZP_PLATFORM_SOCKET_ZEPHYR) && (Z_FEATURE_LINK_UDP_MULTICAST == 1)

#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>

#include "zenoh-pico/collections/string.h"
#include "zenoh-pico/utils/logging.h"
#include "zenoh-pico/utils/pointers.h"

static z_result_t _z_udp_multicast_get_ifindex(const char *iface, int *ifindex) {
    *ifindex = 0;
    if (iface == NULL) {
        return _Z_RES_OK;
    }
#if defined(CONFIG_NET_INTERFACE_NAME)
    int idx = net_if_get_by_name(iface);
    if (idx < 0) {
        _Z_ERROR_LOG(_Z_ERR_GENERIC);
        return _Z_ERR_GENERIC;
    }
    *ifindex = idx;
    return _Z_RES_OK;
#else
    // Interface names are unavailable; fall back to the default interface.
    _ZP_UNUSED(iface);
    return _Z_RES_OK;
#endif
}

#if defined(CONFIG_NET_IPV4)
static z_result_t _z_udp_multicast_join_ipv4(int fd, const struct in_addr *group, int ifindex) {
    struct ip_mreqn mreq;
    (void)memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr = *group;
    mreq.imr_ifindex = ifindex;
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        _Z_ERROR_LOG(_Z_ERR_GENERIC);
        return _Z_ERR_GENERIC;
    }
    return _Z_RES_OK;
}
#endif

#if defined(CONFIG_NET_IPV6)
static z_result_t _z_udp_multicast_join_ipv6(int fd, const struct in6_addr *group, int ifindex) {
    struct ipv6_mreq mreq;
    (void)memset(&mreq, 0, sizeof(mreq));
    mreq.ipv6mr_multiaddr = *group;
    mreq.ipv6mr_ifindex = ifindex;
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        _Z_ERROR_LOG(_Z_ERR_GENERIC);
        return _Z_ERR_GENERIC;
    }
    return _Z_RES_OK;
}
#endif

static z_result_t _z_udp_multicast_join_groups(int fd, int family, const char *join, int ifindex) {
    z_result_t ret = _Z_RES_OK;
    if (join == NULL) {
        return ret;
    }
    char *joins = _z_str_clone(join);
    if (joins == NULL) {
        _Z_ERROR_LOG(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
        return _Z_ERR_SYSTEM_OUT_OF_MEMORY;
    }
    char *cursor = joins;
    while ((ret == _Z_RES_OK) && (cursor != NULL)) {
        char *separator = strchr(cursor, '|');
        if (separator != NULL) {
            *separator = '\0';
        }
#if defined(CONFIG_NET_IPV4)
        if (family == AF_INET) {
            struct in_addr group;
            if (zsock_inet_pton(AF_INET, cursor, &group) != 1) {
                _Z_ERROR_LOG(_Z_ERR_GENERIC);
                ret = _Z_ERR_GENERIC;
            } else {
                ret = _z_udp_multicast_join_ipv4(fd, &group, ifindex);
            }
        } else
#endif
#if defined(CONFIG_NET_IPV6)
            if (family == AF_INET6) {
            struct in6_addr group;
            if (zsock_inet_pton(AF_INET6, cursor, &group) != 1) {
                _Z_ERROR_LOG(_Z_ERR_GENERIC);
                ret = _Z_ERR_GENERIC;
            } else {
                ret = _z_udp_multicast_join_ipv6(fd, &group, ifindex);
            }
        } else
#endif
        {
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            ret = _Z_ERR_GENERIC;
        }
        cursor = (separator != NULL) ? (separator + 1) : NULL;
    }
    z_free(joins);
    return ret;
}

z_result_t _z_open_udp_multicast(_z_sys_net_socket_t *sock, const _z_sys_net_endpoint_t rep, _z_sys_net_endpoint_t *lep,
                                 uint32_t tout, const char *iface) {
    int ifindex = 0;
    z_result_t ret = _z_udp_multicast_get_ifindex(iface, &ifindex);
    if (ret != _Z_RES_OK) {
        return ret;
    }

    struct sockaddr *lsockaddr = NULL;
    unsigned int addrlen = 0;
    if (rep._iptcp->ai_family == AF_INET) {
        lsockaddr = (struct sockaddr *)z_malloc(sizeof(struct sockaddr_in));
        if (lsockaddr != NULL) {
            (void)memset(lsockaddr, 0, sizeof(struct sockaddr_in));
            addrlen = sizeof(struct sockaddr_in);

            struct sockaddr_in *c_laddr = (struct sockaddr_in *)lsockaddr;
            c_laddr->sin_family = AF_INET;
            c_laddr->sin_addr.s_addr = INADDR_ANY;
            c_laddr->sin_port = htons(INADDR_ANY);
        } else {
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            ret = _Z_ERR_GENERIC;
        }
    } else if (rep._iptcp->ai_family == AF_INET6) {
        lsockaddr = (struct sockaddr *)z_malloc(sizeof(struct sockaddr_in6));
        if (lsockaddr != NULL) {
            (void)memset(lsockaddr, 0, sizeof(struct sockaddr_in6));
            addrlen = sizeof(struct sockaddr_in6);

            struct sockaddr_in6 *c_laddr = (struct sockaddr_in6 *)lsockaddr;
            c_laddr->sin6_family = AF_INET6;
            c_laddr->sin6_addr = in6addr_any;
            c_laddr->sin6_port = htons(INADDR_ANY);
            //        c_laddr->sin6_scope_id; // Not needed to be defined
        } else {
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            ret = _Z_ERR_GENERIC;
        }
    } else {
        _Z_ERROR_LOG(_Z_ERR_GENERIC);
        ret = _Z_ERR_GENERIC;
    }

    if (addrlen != 0U) {
        sock->_fd = socket(rep._iptcp->ai_family, rep._iptcp->ai_socktype, rep._iptcp->ai_protocol);
        if (sock->_fd != -1) {
            z_time_t tv;
            tv.tv_sec = tout / (uint32_t)1000;
            tv.tv_usec = (tout % (uint32_t)1000) * (uint32_t)1000;
            if ((ret == _Z_RES_OK) && (setsockopt(sock->_fd, SOL_SOCKET, SO_RCVTIMEO, (char *)&tv, sizeof(tv)) < 0)) {
                // FIXME: setting the setsockopt is consistently failing. Commenting it
                _Z_ERROR_LOG(_Z_ERR_GENERIC);
                // until further inspection. ret = _Z_ERR_GENERIC;
            }

            if ((ret == _Z_RES_OK) && (bind(sock->_fd, lsockaddr, addrlen) < 0)) {
                _Z_ERROR_LOG(_Z_ERR_GENERIC);
                ret = _Z_ERR_GENERIC;
            }

            // Get the randomly assigned port used to discard loopback messages
            if ((ret == _Z_RES_OK) && (getsockname(sock->_fd, lsockaddr, &addrlen) < 0)) {
                _Z_ERROR_LOG(_Z_ERR_GENERIC);
                ret = _Z_ERR_GENERIC;
            }

#if defined(IP_MULTICAST_IF) && defined(CONFIG_NET_IPV4)
            if ((ret == _Z_RES_OK) && (ifindex != 0) && (rep._iptcp->ai_family == AF_INET)) {
                struct ip_mreqn mreq;
                (void)memset(&mreq, 0, sizeof(mreq));
                mreq.imr_ifindex = ifindex;
                if (setsockopt(sock->_fd, IPPROTO_IP, IP_MULTICAST_IF, &mreq, sizeof(mreq)) < 0) {
                    _Z_ERROR_LOG(_Z_ERR_GENERIC);
                    ret = _Z_ERR_GENERIC;
                }
            }
#endif
#if defined(IPV6_MULTICAST_IF) && defined(CONFIG_NET_IPV6)
            if ((ret == _Z_RES_OK) && (ifindex != 0) && (rep._iptcp->ai_family == AF_INET6)) {
                if (setsockopt(sock->_fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &ifindex, sizeof(ifindex)) < 0) {
                    _Z_ERROR_LOG(_Z_ERR_GENERIC);
                    ret = _Z_ERR_GENERIC;
                }
            }
#endif

            if (ret != _Z_RES_OK) {
                zsock_close(sock->_fd);
                sock->_fd = -1;
                z_free(lsockaddr);
                return ret;
            }

            // Create lep endpoint from the locally assigned port. Use
            // getaddrinfo() so that the endpoint can be released with
            // freeaddrinfo() on every Zephyr socket backend.
            char port_str[8];
            uint16_t local_port = 0;
            const char *local_host = NULL;
            if (rep._iptcp->ai_family == AF_INET) {
                local_port = ntohs(((struct sockaddr_in *)lsockaddr)->sin_port);
                local_host = "0.0.0.0";
            } else {
                local_port = ntohs(((struct sockaddr_in6 *)lsockaddr)->sin6_port);
                local_host = "::";
            }
            (void)snprintf(port_str, sizeof(port_str), "%u", (unsigned int)local_port);
            struct addrinfo hints;
            (void)memset(&hints, 0, sizeof(hints));
            hints.ai_family = rep._iptcp->ai_family;
            hints.ai_socktype = rep._iptcp->ai_socktype;
            hints.ai_protocol = rep._iptcp->ai_protocol;
            struct addrinfo *laddr = NULL;
            if (getaddrinfo(local_host, port_str, &hints, &laddr) != 0) {
                _Z_ERROR_LOG(_Z_ERR_GENERIC);
                zsock_close(sock->_fd);
                sock->_fd = -1;
                z_free(lsockaddr);
                return _Z_ERR_GENERIC;
            }
            z_free(lsockaddr);
            lsockaddr = NULL;
            lep->_iptcp = laddr;
        } else {
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            ret = _Z_ERR_GENERIC;
        }

        if (ret != _Z_RES_OK) {
            z_free(lsockaddr);
        }
    } else {
        _Z_ERROR_LOG(_Z_ERR_GENERIC);
        ret = _Z_ERR_GENERIC;
    }

    return ret;
}

z_result_t _z_listen_udp_multicast(_z_sys_net_socket_t *sock, const _z_sys_net_endpoint_t rep, uint32_t tout,
                                   const char *iface, const char *join) {
    int ifindex = 0;
    z_result_t ret = _z_udp_multicast_get_ifindex(iface, &ifindex);
    if (ret != _Z_RES_OK) {
        return ret;
    }

    struct sockaddr *lsockaddr = NULL;
    unsigned int addrlen = 0;
    if (rep._iptcp->ai_family == AF_INET) {
        lsockaddr = (struct sockaddr *)z_malloc(sizeof(struct sockaddr_in));
        if (lsockaddr != NULL) {
            (void)memset(lsockaddr, 0, sizeof(struct sockaddr_in));
            addrlen = sizeof(struct sockaddr_in);

            struct sockaddr_in *c_laddr = (struct sockaddr_in *)lsockaddr;
            c_laddr->sin_family = AF_INET;
            c_laddr->sin_addr.s_addr = INADDR_ANY;
            c_laddr->sin_port = ((struct sockaddr_in *)rep._iptcp->ai_addr)->sin_port;
        } else {
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            ret = _Z_ERR_GENERIC;
        }
    } else if (rep._iptcp->ai_family == AF_INET6) {
        lsockaddr = (struct sockaddr *)z_malloc(sizeof(struct sockaddr_in6));
        if (lsockaddr != NULL) {
            (void)memset(lsockaddr, 0, sizeof(struct sockaddr_in6));
            addrlen = sizeof(struct sockaddr_in6);

            struct sockaddr_in6 *c_laddr = (struct sockaddr_in6 *)lsockaddr;
            c_laddr->sin6_family = AF_INET6;
            c_laddr->sin6_addr = in6addr_any;
            c_laddr->sin6_port = ((struct sockaddr_in6 *)rep._iptcp->ai_addr)->sin6_port;
            //        c_laddr->sin6_scope_id; // Not needed to be defined
        } else {
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            ret = _Z_ERR_GENERIC;
        }
    } else {
        _Z_ERROR_LOG(_Z_ERR_GENERIC);
        ret = _Z_ERR_GENERIC;
    }

    sock->_fd = socket(rep._iptcp->ai_family, rep._iptcp->ai_socktype, rep._iptcp->ai_protocol);
    if (sock->_fd != -1) {
        int optflag = 1;
        if ((ret == _Z_RES_OK) &&
            (setsockopt(sock->_fd, SOL_SOCKET, SO_REUSEADDR, (char *)&optflag, sizeof(optflag)) < 0)) {
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            ret = _Z_ERR_GENERIC;
        }

        z_time_t tv;
        tv.tv_sec = tout / (uint32_t)1000;
        tv.tv_usec = (tout % (uint32_t)1000) * (uint32_t)1000;
        if ((ret == _Z_RES_OK) && (setsockopt(sock->_fd, SOL_SOCKET, SO_RCVTIMEO, (char *)&tv, sizeof(tv)) < 0)) {
            // FIXME: setting the setsockopt is consistently failing. Commenting it
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            // until further inspection. ret = _Z_ERR_GENERIC;
        }

        if ((ret == _Z_RES_OK) && (bind(sock->_fd, lsockaddr, addrlen) < 0)) {
            _Z_ERROR_LOG(_Z_ERR_GENERIC);
            ret = _Z_ERR_GENERIC;
        }

        if (ret == _Z_RES_OK) {
            // Join the primary multicast group on the requested interface.
#if defined(CONFIG_NET_IPV4)
            if (rep._iptcp->ai_family == AF_INET) {
                ret = _z_udp_multicast_join_ipv4(sock->_fd, &((struct sockaddr_in *)rep._iptcp->ai_addr)->sin_addr,
                                                 ifindex);
            } else
#endif
#if defined(CONFIG_NET_IPV6)
                if (rep._iptcp->ai_family == AF_INET6) {
                ret = _z_udp_multicast_join_ipv6(sock->_fd, &((struct sockaddr_in6 *)rep._iptcp->ai_addr)->sin6_addr,
                                                 ifindex);
            } else
#endif
            {
                _Z_ERROR_LOG(_Z_ERR_GENERIC);
                ret = _Z_ERR_GENERIC;
            }
        }

        // Join additional multicast groups listed in the join locator parameter.
        if (ret == _Z_RES_OK) {
            ret = _z_udp_multicast_join_groups(sock->_fd, rep._iptcp->ai_family, join, ifindex);
        }

        if (ret != _Z_RES_OK) {
            zsock_close(sock->_fd);
            sock->_fd = -1;
        }

        z_free(lsockaddr);
    } else {
        _Z_ERROR_LOG(_Z_ERR_GENERIC);
        ret = _Z_ERR_GENERIC;
    }

    return ret;
}

void _z_close_udp_multicast(_z_sys_net_socket_t *sockrecv, _z_sys_net_socket_t *socksend,
                            const _z_sys_net_endpoint_t rep, const _z_sys_net_endpoint_t lep) {
    _ZP_UNUSED(lep);
    if ((sockrecv->_fd >= 0) && (rep._iptcp != NULL)) {
        // Drop the primary group membership. Close alone does not remove the
        // group from the interface on the native Zephyr network stack.
#if defined(CONFIG_NET_IPV4)
        if (rep._iptcp->ai_family == AF_INET) {
            struct ip_mreqn mreq;
            (void)memset(&mreq, 0, sizeof(mreq));
            mreq.imr_multiaddr = ((struct sockaddr_in *)rep._iptcp->ai_addr)->sin_addr;
            (void)setsockopt(sockrecv->_fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
        } else
#endif
#if defined(CONFIG_NET_IPV6)
            if (rep._iptcp->ai_family == AF_INET6) {
            struct ipv6_mreq mreq;
            (void)memset(&mreq, 0, sizeof(mreq));
            mreq.ipv6mr_multiaddr = ((struct sockaddr_in6 *)rep._iptcp->ai_addr)->sin6_addr;
            (void)setsockopt(sockrecv->_fd, IPPROTO_IPV6, IPV6_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
        } else
#endif
        {
            // Other address families never join a multicast group.
        }
    }

    if (sockrecv->_fd >= 0) {
        zsock_close(sockrecv->_fd);
        sockrecv->_fd = -1;
    }
    if (socksend->_fd >= 0) {
        zsock_close(socksend->_fd);
        socksend->_fd = -1;
    }
}

size_t _z_read_udp_multicast(const _z_sys_net_socket_t sock, uint8_t *ptr, size_t len, const _z_sys_net_endpoint_t lep,
                             _z_slice_t *addr) {
    struct sockaddr_storage raddr;
    unsigned int raddrlen = sizeof(struct sockaddr_storage);

    ssize_t rb = 0;
    do {
        rb = recvfrom(sock._fd, ptr, len, 0, (struct sockaddr *)&raddr, &raddrlen);
        if (rb < (ssize_t)0) {
            rb = SIZE_MAX;
            break;
        }

        if (lep._iptcp->ai_family == AF_INET) {
            struct sockaddr_in *a = ((struct sockaddr_in *)lep._iptcp->ai_addr);
            struct sockaddr_in *b = ((struct sockaddr_in *)&raddr);
            if (!((a->sin_port == b->sin_port) && (a->sin_addr.s_addr == b->sin_addr.s_addr))) {
                if (addr != NULL) {
                    addr->len = sizeof(uint32_t) + sizeof(uint16_t);
                    // flawfinder: ignore
                    (void)memcpy((uint8_t *)addr->start, &b->sin_addr.s_addr, sizeof(uint32_t));
                    // flawfinder: ignore
                    (void)memcpy((uint8_t *)(addr->start + sizeof(uint32_t)), &b->sin_port, sizeof(uint16_t));
                }
                break;
            }
        } else if (lep._iptcp->ai_family == AF_INET6) {
            struct sockaddr_in6 *a = ((struct sockaddr_in6 *)lep._iptcp->ai_addr);
            struct sockaddr_in6 *b = ((struct sockaddr_in6 *)&raddr);
            if (!((a->sin6_port == b->sin6_port) &&
                  (memcmp(a->sin6_addr.s6_addr, b->sin6_addr.s6_addr, sizeof(uint32_t) * 4UL) == 0))) {
                // If addr is not NULL, it means that the raddr was requested by the
                // upper-layers
                if (addr != NULL) {
                    addr->len = (sizeof(uint32_t) * 4UL) + sizeof(uint16_t);
                    // flawfinder: ignore
                    (void)memcpy((uint8_t *)addr->start, &b->sin6_addr.s6_addr, sizeof(uint32_t) * 4UL);
                    // flawfinder: ignore
                    (void)memcpy((uint8_t *)(addr->start + (sizeof(uint32_t) * 4UL)), &b->sin6_port, sizeof(uint16_t));
                }
                break;
            }
        } else {
            continue;  // FIXME: support error report on invalid packet to the upper
                       // layer
        }
    } while (1);

    return rb;
}

size_t _z_read_exact_udp_multicast(const _z_sys_net_socket_t sock, uint8_t *ptr, size_t len,
                                   const _z_sys_net_endpoint_t lep, _z_slice_t *addr) {
    size_t n = 0;
    uint8_t *pos = &ptr[0];

    do {
        size_t rb = _z_read_udp_multicast(sock, pos, len - n, lep, addr);
        if ((rb == SIZE_MAX) || (rb == 0)) {
            n = rb;
            break;
        }

        n = n + rb;
        pos = _z_ptr_u8_offset(pos, rb);
    } while (n != len);

    return n;
}

size_t _z_send_udp_multicast(const _z_sys_net_socket_t sock, const uint8_t *ptr, size_t len,
                             _z_sys_net_endpoint_t rep) {
    return sendto(sock._fd, ptr, len, 0, rep._iptcp->ai_addr, rep._iptcp->ai_addrlen);
}

z_result_t _z_udp_multicast_endpoint_init_from_address(_z_sys_net_endpoint_t *ep, const _z_string_t *address) {
    return _z_udp_multicast_default_endpoint_init_from_address(ep, address);
}

void _z_udp_multicast_endpoint_clear(_z_sys_net_endpoint_t *ep) {
    if (ep->_iptcp != NULL) {
        freeaddrinfo(ep->_iptcp);
        ep->_iptcp = NULL;
    }
}

z_result_t _z_udp_multicast_open(_z_sys_net_socket_t *sock, const _z_sys_net_endpoint_t rep, _z_sys_net_endpoint_t *lep,
                                 uint32_t tout, const char *iface) {
    return _z_open_udp_multicast(sock, rep, lep, tout, iface);
}

z_result_t _z_udp_multicast_listen(_z_sys_net_socket_t *sock, const _z_sys_net_endpoint_t rep, uint32_t tout,
                                   const char *iface, const char *join) {
    return _z_listen_udp_multicast(sock, rep, tout, iface, join);
}

void _z_udp_multicast_close(_z_sys_net_socket_t *sockrecv, _z_sys_net_socket_t *socksend,
                            const _z_sys_net_endpoint_t rep, const _z_sys_net_endpoint_t lep) {
    _z_close_udp_multicast(sockrecv, socksend, rep, lep);
}

size_t _z_udp_multicast_read_exact(const _z_sys_net_socket_t sock, uint8_t *ptr, size_t len,
                                   const _z_sys_net_endpoint_t lep, _z_slice_t *ep) {
    return _z_read_exact_udp_multicast(sock, ptr, len, lep, ep);
}

size_t _z_udp_multicast_read(const _z_sys_net_socket_t sock, uint8_t *ptr, size_t len, const _z_sys_net_endpoint_t lep,
                             _z_slice_t *ep) {
    return _z_read_udp_multicast(sock, ptr, len, lep, ep);
}

size_t _z_udp_multicast_write(const _z_sys_net_socket_t sock, const uint8_t *ptr, size_t len,
                              const _z_sys_net_endpoint_t rep) {
    return _z_send_udp_multicast(sock, ptr, len, rep);
}

#endif
