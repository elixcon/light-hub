/* Custom OpenThread compile-time configuration for Elixcon Light Hub.
 *
 * Included at the top of openthread-core-esp32x-ftd-config.h when
 * CONFIG_OPENTHREAD_HEADER_CUSTOM=y. Only overrides macros guarded by #ifndef
 * in that header (Kconfig-driven macros stay in sdkconfig.defaults).
 *
 * Goal: minimal standalone Thread 1.3/1.4 Leader/Router + local SRP/DNS-SD
 * Server for Matter-over-Thread lights (Kajplats) and remotes (Bilresa) within
 * the 4 MB flash / 512 KB SRAM budget. */
#pragma once

/* SRP Server + DNS-SD Server on the Thread interface for local Matter-over-Thread
 * operational service registration and lookup (without pulling in OTBR). */
#define OPENTHREAD_CONFIG_SRP_SERVER_ENABLE                   1
#define OPENTHREAD_CONFIG_SRP_SERVER_AUTO_ENABLE_MODE         1
#define OPENTHREAD_CONFIG_DNSSD_SERVER_ENABLE                 1
#define OPENTHREAD_CONFIG_DNSSD_SERVER_BIND_UNSPECIFIED_NETIF 0
#define OPENTHREAD_CONFIG_ECDSA_ENABLE                        1

/* Needed for otBorderRouterAddOnMeshPrefix() so Thread devices obtain a routable
 * on-mesh IPv6 prefix reachable from light-hub's lwIP sockets. */
#define OPENTHREAD_CONFIG_BORDER_ROUTER_ENABLE                1
#define OPENTHREAD_CONFIG_TMF_NETDATA_SERVICE_ENABLE          1

/* Allow coordinated Zigbee+Thread channel moves (~8.5 s delay) and fast
 * rollback (~1 s) without OpenThread clamping mDelayTimer up to 30 s. */
#define OPENTHREAD_CONFIG_TMF_PENDING_DATASET_MINIMUM_DELAY   1000

/* No periodic MLE Announce on every channel: the radio mux keeps the hardware on
 * Zigbee's channel, so 15 of the 16 could never be sent, and each was tried 80
 * times, about 1200 failed sends in a round of six minutes. */
#define OPENTHREAD_CONFIG_ANNOUNCE_SENDER_ENABLE              0

/* Disable Border Router / Backbone / NAT64 / DHCPv6 / test-harness / HDLC features
 * that a standalone local Thread network does not use. */
#define OPENTHREAD_CONFIG_BORDER_ROUTING_ENABLE               0
#define OPENTHREAD_CONFIG_BACKBONE_ROUTER_ENABLE              0
#define OPENTHREAD_CONFIG_NAT64_BORDER_ROUTING_ENABLE         0
#define OPENTHREAD_CONFIG_DHCP6_CLIENT_ENABLE                 0
#define OPENTHREAD_CONFIG_DHCP6_SERVER_ENABLE                 0
#define OPENTHREAD_CONFIG_PING_SENDER_ENABLE                  0
#define OPENTHREAD_CONFIG_REFERENCE_DEVICE_ENABLE             0
#define OPENTHREAD_CONFIG_NCP_HDLC_ENABLE                     0
#define OPENTHREAD_CONFIG_DUA_ENABLE                          0
#define OPENTHREAD_CONFIG_MLR_ENABLE                          0
#define OPENTHREAD_CONFIG_COAP_API_ENABLE                     0
#define OPENTHREAD_CONFIG_DNS_UPSTREAM_QUERY_ENABLE           0
#define OPENTHREAD_CONFIG_PLATFORM_UDP_ENABLE                 0
#define OPENTHREAD_CONFIG_OPERATIONAL_DATASET_AUTO_INIT       0
#define OPENTHREAD_CONFIG_MESHCOP_STEERING_DATA_API_ENABLE    0
