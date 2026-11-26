/**
 * @file net_dns.h
 * @brief Lightweight UDP Captive Portal DNS server resolving A queries to SoftAP IP.
 */

#ifndef NET_DNS_H
#define NET_DNS_H

#include <esp_netif.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NET_DNS_MAX_RULES 1

#define NET_DNS_CONFIG_SINGLE(queried_name, netif_key)         \
    {                                                          \
        .num_of_entries = 1,                                   \
        .item = {{.name = queried_name, .if_key = netif_key}}, \
    }

typedef struct
{
    const char *name;
    const char *if_key;
    esp_ip4_addr_t ip;
} net_dns_entry_t;

typedef struct
{
    int num_of_entries;
    net_dns_entry_t item[NET_DNS_MAX_RULES];
} net_dns_config_t;

typedef struct net_dns_server *net_dns_handle_t;

/**
 * @brief Allocate and start Captive Portal DNS responder task on UDP/53.
 *
 * @param[in] config Pointer to DNS matching rules (must not be NULL)
 * @return net_dns_handle_t Valid server handle on success, NULL on failure
 */
net_dns_handle_t net_dns_start(const net_dns_config_t *config);

/**
 * @brief Stop DNS responder task, close UDP socket, and free server handle.
 */
void net_dns_stop(net_dns_handle_t handle);

#ifdef __cplusplus
}
#endif

#endif /* NET_DNS_H */
