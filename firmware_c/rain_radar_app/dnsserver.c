/*
 * Lightweight catch-all DNS server for lwIP (AP captive portal mode).
 * Resolves all standard DNS queries to the Pico AP's IPv4 address so
 * phones/computers automatically detect the captive portal.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "dnsserver.h"
#include "lwip/udp.h"

#define PORT_DNS_SERVER 53
#define MAX_DNS_MSG_SIZE 300

typedef struct dns_header_t_ {
    uint16_t id;
    uint16_t flags;
    uint16_t question_count;
    uint16_t answer_record_count;
    uint16_t authority_record_count;
    uint16_t additional_record_count;
} dns_header_t;

static int dns_socket_new_dgram(struct udp_pcb **udp, void *cb_data, udp_recv_fn cb_udp_recv) {
    *udp = udp_new();
    if (*udp == NULL) {
        return -ENOMEM;
    }
    udp_recv(*udp, cb_udp_recv, (void *)cb_data);
    return 0;
}

static void dns_socket_free(struct udp_pcb **udp) {
    if (*udp != NULL) {
        udp_remove(*udp);
        *udp = NULL;
    }
}

static int dns_socket_bind(struct udp_pcb **udp, uint16_t port) {
    return udp_bind(*udp, IP_ANY_TYPE, port);
}

static void dns_server_process(void *arg, struct udp_pcb *upcb, struct pbuf *p, const ip_addr_t *src_addr, u16_t src_port) {
    dns_server_t *d = (dns_server_t *)arg;
    (void)upcb;

    uint8_t dns_msg[MAX_DNS_MSG_SIZE];
    dns_header_t *dns_hdr = (dns_header_t *)dns_msg;

    size_t msg_len = pbuf_copy_partial(p, dns_msg, sizeof(dns_msg), 0);
    if (msg_len < sizeof(dns_header_t)) {
        goto ignore_request;
    }

    // Only respond to standard queries (QR=0, OPCODE=0)
    uint16_t flags = lwip_ntohs(dns_hdr->flags);
    if ((flags & 0xF800) != 0) {
        goto ignore_request;
    }

    uint16_t question_count = lwip_ntohs(dns_hdr->question_count);
    if (question_count < 1) {
        goto ignore_request;
    }

    // Walk past the QNAME in the first question
    size_t pos = sizeof(dns_header_t);
    while (pos < msg_len && dns_msg[pos] != 0) {
        uint8_t label_len = dns_msg[pos];
        if ((label_len & 0xC0) != 0) {
            // Pointer not expected in query QNAME
            goto ignore_request;
        }
        pos += 1 + label_len;
    }
    // Need null terminator (1) + QTYPE (2) + QCLASS (2)
    if (pos + 5 > msg_len) {
        goto ignore_request;
    }
    size_t answer_offset = pos + 5;

    // Need 16 bytes for the answer record
    if (answer_offset + 16 > sizeof(dns_msg)) {
        goto ignore_request;
    }

    // Build response header: QR=1, AA=1, RD copied, RCODE=0
    dns_hdr->flags = lwip_htons(0x8400 | (flags & 0x0100));
    dns_hdr->question_count = lwip_htons(1);
    dns_hdr->answer_record_count = lwip_htons(1);
    dns_hdr->authority_record_count = 0;
    dns_hdr->additional_record_count = 0;

    uint8_t *ans = &dns_msg[answer_offset];
    // Name pointer to offset 12 (start of first QNAME)
    ans[0] = 0xC0;
    ans[1] = 0x0C;
    // Type: A (1)
    ans[2] = 0x00;
    ans[3] = 0x01;
    // Class: IN (1)
    ans[4] = 0x00;
    ans[5] = 0x01;
    // TTL: 60 seconds
    ans[6] = 0x00;
    ans[7] = 0x00;
    ans[8] = 0x00;
    ans[9] = 0x3C;
    // RDLENGTH: 4
    ans[10] = 0x00;
    ans[11] = 0x04;
    // RDATA: AP IPv4 address
    uint32_t ip4 = ip4_addr_get_u32(ip_2_ip4(&d->ip));
    memcpy(&ans[12], &ip4, 4);

    size_t resp_len = answer_offset + 16;
    struct pbuf *resp = pbuf_alloc(PBUF_TRANSPORT, (u16_t)resp_len, PBUF_RAM);
    if (resp != NULL) {
        memcpy(resp->payload, dns_msg, resp_len);
        udp_sendto(d->udp, resp, src_addr, src_port);
        pbuf_free(resp);
    }

ignore_request:
    pbuf_free(p);
}

void dns_server_init(dns_server_t *d, ip_addr_t *ip) {
    memset(d, 0, sizeof(*d));
    ip_addr_copy(d->ip, *ip);
    dns_socket_new_dgram(&d->udp, d, dns_server_process);
    dns_socket_bind(&d->udp, PORT_DNS_SERVER);
}

void dns_server_deinit(dns_server_t *d) {
    dns_socket_free(&d->udp);
}
