/**
 * @file net_dns.c
 * @brief Captive Portal UDP DNS server implementation.
 */

#include "net_dns.h"
#include "lock_config.h"
#include <errno.h>
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "net_dns";

#define NET_DNS_PORT           53
#define NET_DNS_MAX_PKT        256U
#define NET_DNS_RECV_TMO_US    500000L
#define NET_DNS_STOP_WAIT_MS   1500U
#define NET_DNS_QR_MASK     0x8000U
#define NET_DNS_OPCODE_MASK 0x7800U
#define NET_DNS_TYPE_A      0x0001U
#define NET_DNS_ANS_TTL_SEC 300U

typedef struct __attribute__((__packed__))
{
    uint16_t id;
    uint16_t flags;
    uint16_t qd_count;
    uint16_t an_count;
    uint16_t ns_count;
    uint16_t ar_count;
} dns_header_t;

typedef struct __attribute__((__packed__))
{
    uint16_t type;
    uint16_t qclass;
} dns_question_t;

typedef struct __attribute__((__packed__))
{
    uint16_t ptr_offset;
    uint16_t type;
    uint16_t rclass;
    uint32_t ttl;
    uint16_t addr_len;
    uint32_t ip_addr;
} dns_answer_t;

struct net_dns_server
{
    volatile bool started;
    TaskHandle_t task;
    SemaphoreHandle_t done_sem;
    int num_of_entries;
    net_dns_entry_t entry[];
};

static const char *parse_dns_name(const char *raw_name, const char *pkt_end,
                                  char *out_name, size_t max_len)
{
    if (raw_name == NULL || pkt_end == NULL || out_name == NULL || max_len == 0U)
    {
        return NULL;
    }

    const uint8_t *label = (const uint8_t *)raw_name;
    const uint8_t *end = (const uint8_t *)pkt_end;
    size_t pos = 0;

    while (label < end)
    {
        uint8_t seg_len = *label;
        if (seg_len == 0U)
        {
            out_name[(pos == 0U) ? 0U : (pos - 1U)] = '\0';
            return (const char *)(label + 1);
        }
        /* Reject compression pointers (0xC0) or truncated labels */
        if ((seg_len & 0xC0U) != 0U || (size_t)(end - (label + 1)) < seg_len)
        {
            return NULL;
        }
        if (pos + seg_len + 1U > max_len)
        {
            return NULL;
        }
        memcpy(out_name + pos, label + 1, seg_len);
        out_name[pos + seg_len] = '.';
        pos += (size_t)seg_len + 1U;
        label += (size_t)seg_len + 1U;
    }
    return NULL;
}

static int build_dns_reply(const char *req, size_t req_len, char *reply,
                           size_t max_reply_len, net_dns_handle_t h)
{
    if (req_len < (sizeof(dns_header_t) + 1U + sizeof(dns_question_t)) || req_len > max_reply_len)
    {
        return -1;
    }

    memset(reply, 0, max_reply_len);
    memcpy(reply, req, req_len);

    dns_header_t *hdr = (dns_header_t *)reply;
    uint16_t flags = ntohs(hdr->flags);
    if ((flags & (NET_DNS_QR_MASK | NET_DNS_OPCODE_MASK)) != 0U)
    {
        return 0;
    }

    hdr->flags = htons((uint16_t)(flags | NET_DNS_QR_MASK));
    uint16_t qd_count = ntohs(hdr->qd_count);
    uint16_t an_count = 0;

    char *ans_ptr = reply + req_len;
    const char *qd_ptr = reply + sizeof(dns_header_t);
    const char *req_end = reply + req_len;
    const char *reply_end = reply + max_reply_len;
    char name[128];

    for (uint16_t q = 0; q < qd_count; q++)
    {
        const char *qend = parse_dns_name(qd_ptr, req_end, name, sizeof(name));
        if (qend == NULL || (size_t)(req_end - qend) < sizeof(dns_question_t))
        {
            return -1;
        }

        const dns_question_t *question = (const dns_question_t *)qend;
        uint16_t qtype = ntohs(question->type);
        uint16_t qclass = ntohs(question->qclass);

        if (qtype == NET_DNS_TYPE_A)
        {
            esp_ip4_addr_t ip = {.addr = IPADDR_ANY};
            for (int i = 0; i < h->num_of_entries; i++)
            {
                if (strcmp(h->entry[i].name, "*") == 0 || strcmp(h->entry[i].name, name) == 0)
                {
                    if (h->entry[i].if_key != NULL)
                    {
                        esp_netif_t *netif = esp_netif_get_handle_from_ifkey(h->entry[i].if_key);
                        if (netif != NULL)
                        {
                            esp_netif_ip_info_t info;
                            if (esp_netif_get_ip_info(netif, &info) == ESP_OK)
                            {
                                ip.addr = info.ip.addr;
                            }
                        }
                        break;
                    }
                    if (h->entry[i].ip.addr != IPADDR_ANY)
                    {
                        ip.addr = h->entry[i].ip.addr;
                        break;
                    }
                }
            }

            if (ip.addr != IPADDR_ANY)
            {
                if ((size_t)(reply_end - ans_ptr) < sizeof(dns_answer_t))
                {
                    break;
                }
                dns_answer_t *ans = (dns_answer_t *)ans_ptr;
                ans->ptr_offset = htons(0xC000U | (uint16_t)(qd_ptr - reply));
                ans->type = htons(qtype);
                ans->rclass = htons(qclass);
                ans->ttl = htonl(NET_DNS_ANS_TTL_SEC);
                ans->addr_len = htons((uint16_t)sizeof(ip.addr));
                ans->ip_addr = ip.addr;

                ans_ptr += sizeof(dns_answer_t);
                an_count++;
            }
        }
        qd_ptr = qend + sizeof(dns_question_t);
    }

    hdr->an_count = htons(an_count);
    hdr->ns_count = 0;
    hdr->ar_count = 0;
    return (int)(ans_ptr - reply);
}

static void dns_task(void *arg)
{
    char rx_buf[NET_DNS_MAX_PKT];
    char tx_buf[NET_DNS_MAX_PKT];
    net_dns_handle_t handle = (net_dns_handle_t)arg;

    while (handle->started)
    {
        struct sockaddr_in dest = {
            .sin_family = AF_INET,
            .sin_port = htons(NET_DNS_PORT),
            .sin_addr.s_addr = htonl(INADDR_ANY),
        };

        int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
        if (sock < 0)
        {
            ESP_LOGE(TAG, "Socket create failed (errno=%d)", errno);
            break;
        }

        struct timeval rcv_tmo = {
            .tv_sec = 0,
            .tv_usec = NET_DNS_RECV_TMO_US,
        };
        if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv_tmo, sizeof(rcv_tmo)) < 0)
        {
            ESP_LOGW(TAG, "SO_RCVTIMEO failed (errno=%d)", errno);
        }

        if (bind(sock, (struct sockaddr *)&dest, sizeof(dest)) < 0)
        {
            ESP_LOGE(TAG, "Socket bind failed (errno=%d)", errno);
            close(sock);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        ESP_LOGI(TAG, "Captive Portal DNS listening on UDP/%d", NET_DNS_PORT);

        while (handle->started)
        {
            struct sockaddr_in src_addr;
            socklen_t socklen = sizeof(src_addr);
            int len = recvfrom(sock, rx_buf, sizeof(rx_buf), 0, (struct sockaddr *)&src_addr, &socklen);
            if (len < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    continue;
                }
                if (handle->started)
                {
                    ESP_LOGE(TAG, "recvfrom failed (errno=%d)", errno);
                }
                break;
            }

            int reply_len = build_dns_reply(rx_buf, (size_t)len, tx_buf, sizeof(tx_buf), handle);
            if (reply_len > 0)
            {
                if (sendto(sock, tx_buf, (size_t)reply_len, 0, (struct sockaddr *)&src_addr, socklen) < 0)
                {
                    ESP_LOGE(TAG, "sendto failed (errno=%d)", errno);
                    break;
                }
            }
        }

        close(sock);
    }

    handle->task = NULL;
    if (handle->done_sem != NULL)
    {
        xSemaphoreGive(handle->done_sem);
    }
    vTaskDelete(NULL);
}

net_dns_handle_t net_dns_start(const net_dns_config_t *config)
{
    ESP_RETURN_ON_FALSE(config != NULL && config->num_of_entries > 0, NULL, TAG, "Invalid DNS config");

    net_dns_handle_t handle = calloc(1, sizeof(struct net_dns_server) +
                                        (size_t)config->num_of_entries * sizeof(net_dns_entry_t));
    ESP_RETURN_ON_FALSE(handle != NULL, NULL, TAG, "No memory for DNS handle");

    handle->done_sem = xSemaphoreCreateBinary();
    if (handle->done_sem == NULL)
    {
        free(handle);
        return NULL;
    }

    handle->started = true;
    handle->num_of_entries = config->num_of_entries;
    memcpy(handle->entry, config->item, (size_t)config->num_of_entries * sizeof(net_dns_entry_t));

    if (xTaskCreate(dns_task, "net_dns", LOCK_TASK_STACK_DNS, handle,
                    LOCK_TASK_PRIO_DNS, &handle->task) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create net_dns task");
        vSemaphoreDelete(handle->done_sem);
        free(handle);
        return NULL;
    }
    return handle;
}

void net_dns_stop(net_dns_handle_t handle)
{
    if (handle == NULL)
    {
        return;
    }
    handle->started = false;
    if (handle->done_sem != NULL)
    {
        if (xSemaphoreTake(handle->done_sem, pdMS_TO_TICKS(NET_DNS_STOP_WAIT_MS)) != pdTRUE)
        {
            ESP_LOGE(TAG, "Timed out waiting for net_dns task shutdown");
            return;
        }
        vSemaphoreDelete(handle->done_sem);
        handle->done_sem = NULL;
    }
    free(handle);
}
