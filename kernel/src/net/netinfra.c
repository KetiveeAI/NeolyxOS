/*
 * NeolyxOS Network Infrastructure Implementation
 * 
 * Bridges, VLANs, firewall, NAT, QoS, routing.
 * 
 * Copyright (c) 2025 KetiveeAI.
 */

#include "net/netinfra.h"
#include "net/tcpip.h"
#include "mm/kheap.h"
#include "core/syscall.h"   /* errno values */
#include "core/nx_sock.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* ============ State ============ */

static net_bridge_t *bridges = NULL;
static net_vlan_t *vlans = NULL;
static net_vnic_t *vnics = NULL;

static nat_entry_t *nat_entries = NULL;
static route_entry_t *routes = NULL;
static dns_server_t *dns_servers = NULL;

static int ip_forwarding = 0;

/* ============ Helpers ============ */

static void ni_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static int ni_strcmp(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a - *b;
}

static int ip_match(ipv4_addr_t ip, ipv4_addr_t network, ipv4_addr_t mask) {
    for (int i = 0; i < 4; i++) {
        if ((ip.bytes[i] & mask.bytes[i]) != (network.bytes[i] & mask.bytes[i])) {
            return 0;
        }
    }
    return 1;
}

static void serial_ip(ipv4_addr_t ip) {
    for (int i = 0; i < 4; i++) {
        if (i > 0) serial_putc('.');
        int v = ip.bytes[i];
        if (v >= 100) serial_putc('0' + v / 100);
        if (v >= 10) serial_putc('0' + (v / 10) % 10);
        serial_putc('0' + v % 10);
    }
}

/* ============ Network Infrastructure Init ============ */

int netinfra_init(void) {
    serial_puts("[NETINFRA] Initializing network infrastructure...\n");
    
    bridges = NULL;
    vlans = NULL;
    vnics = NULL;

    nat_entries = NULL;
    routes = NULL;
    
    /* Add default DNS servers */
    dns_server_t *dns1 = (dns_server_t *)kzalloc(sizeof(dns_server_t));
    if (dns1) {
        dns1->address.bytes[0] = 8;
        dns1->address.bytes[1] = 8;
        dns1->address.bytes[2] = 8;
        dns1->address.bytes[3] = 8;
        dns1->priority = 1;
        dns1->next = dns_servers;
        dns_servers = dns1;
    }
    
    dns_server_t *dns2 = (dns_server_t *)kzalloc(sizeof(dns_server_t));
    if (dns2) {
        dns2->address.bytes[0] = 1;
        dns2->address.bytes[1] = 1;
        dns2->address.bytes[2] = 1;
        dns2->address.bytes[3] = 1;
        dns2->priority = 2;
        dns2->next = dns_servers;
        dns_servers = dns2;
    }
    
    serial_puts("[NETINFRA] Ready\n");
    return 0;
}

/* ============ Bridge API ============ */

net_bridge_t *bridge_create(const char *name) {
    net_bridge_t *br = (net_bridge_t *)kzalloc(sizeof(net_bridge_t));
    if (!br) return NULL;
    
    ni_strcpy(br->name, name, 16);
    ni_strcpy(br->interface.name, name, 16);
    br->interface.type = NET_IF_ETHERNET;
    br->interface.state = NET_STATE_DOWN;
    br->enabled = 0;
    br->stp_enabled = 0;
    
    br->next = bridges;
    bridges = br;
    
    serial_puts("[NETINFRA] Created bridge: ");
    serial_puts(name);
    serial_puts("\n");
    
    return br;
}

int bridge_delete(net_bridge_t *br) {
    if (!br) return -1;
    
    if (bridges == br) {
        bridges = br->next;
    } else {
        net_bridge_t *prev = bridges;
        while (prev && prev->next != br) prev = prev->next;
        if (prev) prev->next = br->next;
    }
    
    kfree(br);
    return 0;
}

int bridge_add_interface(net_bridge_t *br, net_interface_t *iface) {
    if (!br || !iface) return -1;
    if (br->member_count >= 16) return -1;
    
    br->members[br->member_count++] = iface;
    
    serial_puts("[NETINFRA] Added ");
    serial_puts(iface->name);
    serial_puts(" to ");
    serial_puts(br->name);
    serial_puts("\n");
    
    return 0;
}

int bridge_remove_interface(net_bridge_t *br, net_interface_t *iface) {
    if (!br || !iface) return -1;
    
    for (int i = 0; i < br->member_count; i++) {
        if (br->members[i] == iface) {
            for (int j = i; j < br->member_count - 1; j++) {
                br->members[j] = br->members[j + 1];
            }
            br->member_count--;
            return 0;
        }
    }
    
    return -1;
}

int bridge_set_stp(net_bridge_t *br, int enabled) {
    if (!br) return -1;
    br->stp_enabled = enabled ? 1 : 0;
    return 0;
}

net_bridge_t *bridge_get(const char *name) {
    net_bridge_t *br = bridges;
    while (br) {
        if (ni_strcmp(br->name, name) == 0) return br;
        br = br->next;
    }
    return NULL;
}

/* ============ VLAN API ============ */

net_vlan_t *vlan_create(net_interface_t *parent, uint16_t vlan_id) {
    if (!parent || vlan_id < 1 || vlan_id > 4094) return NULL;
    
    net_vlan_t *vlan = (net_vlan_t *)kzalloc(sizeof(net_vlan_t));
    if (!vlan) return NULL;
    
    /* Name: eth0.100 */
    int i = 0;
    while (parent->name[i] && i < 10) {
        vlan->name[i] = parent->name[i];
        i++;
    }
    vlan->name[i++] = '.';
    if (vlan_id >= 1000) vlan->name[i++] = '0' + (vlan_id / 1000);
    if (vlan_id >= 100) vlan->name[i++] = '0' + ((vlan_id / 100) % 10);
    if (vlan_id >= 10) vlan->name[i++] = '0' + ((vlan_id / 10) % 10);
    vlan->name[i++] = '0' + (vlan_id % 10);
    vlan->name[i] = '\0';
    
    vlan->vlan_id = vlan_id;
    vlan->parent = parent;
    ni_strcpy(vlan->interface.name, vlan->name, 16);
    vlan->interface.type = NET_IF_ETHERNET;
    
    vlan->next = vlans;
    vlans = vlan;
    
    serial_puts("[NETINFRA] Created VLAN: ");
    serial_puts(vlan->name);
    serial_puts("\n");
    
    return vlan;
}

int vlan_delete(net_vlan_t *vlan) {
    if (!vlan) return -1;
    
    if (vlans == vlan) {
        vlans = vlan->next;
    } else {
        net_vlan_t *prev = vlans;
        while (prev && prev->next != vlan) prev = prev->next;
        if (prev) prev->next = vlan->next;
    }
    
    kfree(vlan);
    return 0;
}

/* ============ Virtual NIC API ============ */

net_vnic_t *vnic_create(const char *name, vnic_type_t type) {
    net_vnic_t *vnic = (net_vnic_t *)kzalloc(sizeof(net_vnic_t));
    if (!vnic) return NULL;
    
    ni_strcpy(vnic->name, name, 16);
    vnic->type = type;
    vnic->fd = -1;  /* Will be assigned when opened */
    
    ni_strcpy(vnic->interface.name, name, 16);
    vnic->interface.type = NET_IF_ETHERNET;
    
    vnic->next = vnics;
    vnics = vnic;
    
    serial_puts("[NETINFRA] Created ");
    serial_puts(type == VNIC_TYPE_TAP ? "TAP" : "TUN");
    serial_puts(": ");
    serial_puts(name);
    serial_puts("\n");
    
    return vnic;
}

int vnic_delete(net_vnic_t *vnic) {
    if (!vnic) return -1;
    
    if (vnics == vnic) {
        vnics = vnic->next;
    } else {
        net_vnic_t *prev = vnics;
        while (prev && prev->next != vnic) prev = prev->next;
        if (prev) prev->next = vnic->next;
    }
    
    kfree(vnic);
    return 0;
}



/* ============ NAT API ============ */

int nat_enable_forwarding(int enabled) {
    ip_forwarding = enabled ? 1 : 0;
    serial_puts("[NAT] IP forwarding ");
    serial_puts(enabled ? "enabled\n" : "disabled\n");
    return 0;
}

int nat_add_forward(uint16_t external_port, ipv4_addr_t internal_ip,
                    uint16_t internal_port, uint8_t protocol) {
    nat_entry_t *entry = (nat_entry_t *)kzalloc(sizeof(nat_entry_t));
    if (!entry) return -1;
    
    entry->external_port = external_port;
    entry->internal_ip = internal_ip;
    entry->internal_port = internal_port;
    entry->protocol = protocol;
    
    entry->next = nat_entries;
    nat_entries = entry;
    
    serial_puts("[NAT] Port forward: ");
    serial_putc('0' + (external_port / 10000) % 10);
    serial_putc('0' + (external_port / 1000) % 10);
    serial_putc('0' + (external_port / 100) % 10);
    serial_putc('0' + (external_port / 10) % 10);
    serial_putc('0' + external_port % 10);
    serial_puts(" -> ");
    serial_ip(internal_ip);
    serial_puts("\n");
    
    return 0;
}

int nat_enable_masquerade(net_interface_t *iface) {
    if (!iface) return -1;
    
    serial_puts("[NAT] Masquerade on ");
    serial_puts(iface->name);
    serial_puts("\n");
    
    return 0;
}

/* ============ DNS API ============ */

int dns_add_server(ipv4_addr_t address, int priority) {
    dns_server_t *srv = (dns_server_t *)kzalloc(sizeof(dns_server_t));
    if (!srv) return -1;
    
    srv->address = address;
    srv->priority = priority;
    srv->next = dns_servers;
    dns_servers = srv;
    
    serial_puts("[DNS] Added server: ");
    serial_ip(address);
    serial_puts("\n");
    
    return 0;
}

/*
 * DNS stub resolver (A records), behind net.resolve (134) and
 * dns_resolve(). Spec: docs/desktop/proposals/net.md, "net.resolve".
 *
 *   - Asks the servers DHCP gave the default interface, then the static
 *     ones (dns_servers), 2 tries each, inside one time budget.
 *   - Every query has a random id and goes out from a random port; a
 *     reply counts only if it comes from the server's address and port 53,
 *     carries the id and repeats the question byte for byte.
 *   - Up to NX_RESOLVE_MAX_ADDRS addresses per name are cached for their
 *     record TTL (at most 1 hour) in DNS_CACHE_SIZE entries. Failures are
 *     not cached.
 *   - Returns the number of addresses, or -ENETUNREACH (no configured
 *     interface), -ENOENT (no such name, or no A record), -ETIMEDOUT (no
 *     server answered), -EIO (every server failed), -EINVAL (bad name).
 * Must not be called on the network input path.
 */
#define DNS_TRY_TIMEOUT_MS  2000u
#define DNS_TRIES           2
#define DNS_CACHE_SIZE      32
#define DNS_TTL_MAX_S       3600u

typedef struct {
    char        name[NX_RESOLVE_MAX_NAME + 1];   /* lower case, no trailing dot */
    uint8_t     count;
    ipv4_addr_t addrs[NX_RESOLVE_MAX_ADDRS];
    uint64_t    expires_ms;                       /* 0 = empty */
} dns_cache_entry_t;

static dns_cache_entry_t dns_cache[DNS_CACHE_SIZE];

/*
 * Check a host name and copy it, lower-cased and without a trailing dot,
 * into out (NX_RESOLVE_MAX_NAME + 1 bytes). Labels are 1-63 bytes of
 * A-Z a-z 0-9 '-', not starting or ending with '-'. Returns the length
 * or -EINVAL.
 */
int dns_normalize_name(const char *in, uint32_t len, char *out) {
    if (!in || !out) return -EINVAL;
    if (len > 0 && in[len - 1] == '.') len--;
    if (len == 0 || len > NX_RESOLVE_MAX_NAME) return -EINVAL;

    uint32_t label = 0;
    for (uint32_t i = 0; i < len; i++) {
        char c = in[i];
        if (c == '.') {
            if (label == 0 || out[i - 1] == '-') return -EINVAL;
            label = 0;
        } else {
            int alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9');
            if (!alnum && c != '-') return -EINVAL;
            if (c == '-' && label == 0) return -EINVAL;
            if (++label > 63) return -EINVAL;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        }
        out[i] = c;
    }
    if (label == 0 || out[len - 1] == '-') return -EINVAL;
    out[len] = '\0';
    return (int)len;
}

/* "a.b.c.d" with each part 0-255 and no leading zeros beyond "0" */
static int dns_parse_literal(const char *name, ipv4_addr_t *out) {
    int part = 0, digits = 0;
    uint32_t v = 0;
    for (const char *p = name; ; p++) {
        if (*p >= '0' && *p <= '9') {
            if (digits > 0 && v == 0) return 0;     /* leading zero */
            v = v * 10 + (uint32_t)(*p - '0');
            if (++digits > 3 || v > 255) return 0;
        } else if (*p == '.' || *p == '\0') {
            if (digits == 0 || part > 3) return 0;
            out->bytes[part++] = (uint8_t)v;
            v = 0;
            digits = 0;
            if (*p == '\0') break;
        } else {
            return 0;
        }
    }
    return part == 4;
}

static int dns_build_query(const char *name, uint16_t txid, uint8_t *q, int cap) {
    int pos = 0;
    if (cap < 12 + NX_RESOLVE_MAX_NAME + 2 + 4) return -1;
    q[pos++] = (uint8_t)(txid >> 8);
    q[pos++] = (uint8_t)txid;
    q[pos++] = 0x01;    /* RD */
    q[pos++] = 0x00;
    q[pos++] = 0x00; q[pos++] = 0x01;   /* QDCOUNT 1 */
    for (int i = 0; i < 6; i++) q[pos++] = 0;

    const char *p = name;
    while (*p) {
        const char *dot = p;
        while (*dot && *dot != '.') dot++;
        int label_len = (int)(dot - p);
        q[pos++] = (uint8_t)label_len;
        for (int i = 0; i < label_len; i++) q[pos++] = (uint8_t)p[i];
        p = (*dot == '.') ? dot + 1 : dot;
    }
    q[pos++] = 0x00;
    q[pos++] = 0x00; q[pos++] = 0x01;   /* QTYPE A */
    q[pos++] = 0x00; q[pos++] = 0x01;   /* QCLASS IN */
    return pos;
}

/* Skip a (possibly compressed) name. Returns the new offset or -1. */
static int dns_skip_name(const uint8_t *r, int len, int pos) {
    int guard = 0;
    while (pos < len && guard++ < 128) {
        uint8_t b = r[pos];
        if (b == 0) return pos + 1;
        if ((b & 0xC0) == 0xC0) return (pos + 2 <= len) ? pos + 2 : -1;
        if (b & 0xC0) return -1;
        pos += b + 1;
    }
    return -1;
}

/*
 * Parse a reply to query q (qlen bytes). Returns the number of A
 * addresses copied (> 0), -ENOENT, or -EIO. *ttl_s gets the smallest TTL.
 * A records anywhere in the answer section count: recursive servers put
 * the CNAME chain and its addresses there.
 */
static int dns_parse_reply(const uint8_t *r, int len, const uint8_t *q, int qlen,
                           ipv4_addr_t *out, int cap, uint32_t *ttl_s) {
    if (len < 12 || qlen < 12) return -EIO;
    if (r[0] != q[0] || r[1] != q[1]) return -EIO;          /* id */
    if (!(r[2] & 0x80) || (r[2] & 0x78) != 0) return -EIO;  /* response, opcode 0 */
    int rcode = r[3] & 0x0F;
    if (rcode == 3) return -ENOENT;                          /* NXDOMAIN */
    if (rcode != 0) {
        serial_puts("[DNS] Server returned error code ");
        serial_putc((char)('0' + (rcode % 10)));
        serial_puts("\n");
        return -EIO;
    }
    int qd = (r[4] << 8) | r[5];
    int an = (r[6] << 8) | r[7];
    if (qd != 1) return -EIO;

    /* The question must come back exactly as asked */
    int qbody = qlen - 12;
    if (12 + qbody > len) return -EIO;
    for (int i = 0; i < qbody; i++) {
        if (r[12 + i] != q[12 + i]) return -EIO;
    }

    int pos = 12 + qbody;
    int count = 0;
    uint32_t ttl_min = DNS_TTL_MAX_S;
    for (int i = 0; i < an; i++) {
        pos = dns_skip_name(r, len, pos);
        if (pos < 0 || pos + 10 > len) return count > 0 ? count : -EIO;
        uint16_t type = (uint16_t)((r[pos] << 8) | r[pos + 1]);
        uint16_t klass = (uint16_t)((r[pos + 2] << 8) | r[pos + 3]);
        uint32_t ttl = ((uint32_t)r[pos + 4] << 24) | ((uint32_t)r[pos + 5] << 16) |
                       ((uint32_t)r[pos + 6] << 8) | r[pos + 7];
        uint16_t rdlen = (uint16_t)((r[pos + 8] << 8) | r[pos + 9]);
        pos += 10;
        if (pos + rdlen > len) return count > 0 ? count : -EIO;
        if (type == 1 && klass == 1 && rdlen == 4 && count < cap) {
            for (int k = 0; k < 4; k++) out[count].bytes[k] = r[pos + k];
            count++;
            if (ttl < ttl_min) ttl_min = ttl;
        }
        pos += rdlen;   /* CNAME and others: keep looking */
    }
    if (count == 0) return -ENOENT;                          /* no A record */
    *ttl_s = ttl_min;
    return count;
}

/* One server, up to DNS_TRIES queries, within the deadline. */
static int dns_ask(net_interface_t *iface, ipv4_addr_t server, const char *name,
                   uint64_t deadline, ipv4_addr_t *out, int cap, uint32_t *ttl_s) {
    uint8_t query[12 + NX_RESOLVE_MAX_NAME + 2 + 4];
    uint8_t resp[512];
    int result = -ETIMEDOUT;

    for (int attempt = 0; attempt < DNS_TRIES; attempt++) {
        uint64_t now = network_now_ms();
        if (now >= deadline) break;
        uint32_t wait = (uint32_t)(deadline - now);
        if (wait > DNS_TRY_TIMEOUT_MS) wait = DNS_TRY_TIMEOUT_MS;

        uint16_t txid = (uint16_t)net_random32();
        int qlen = dns_build_query(name, txid, query, sizeof(query));
        if (qlen < 0) return -EINVAL;

        int n = net_udp_query(iface, server, PORT_DNS, query, (uint32_t)qlen,
                              resp, sizeof(resp), wait);
        if (n == -EBUSY) {          /* another lookup holds the query slot */
            network_wait(5);
            attempt--;
            continue;
        }
        if (n > 0) {
            result = dns_parse_reply(resp, n, query, qlen, out, cap, ttl_s);
            if (result > 0 || result == -ENOENT) return result;
        } else if (n < 0) {
            return n == -ENXIO ? -ENETUNREACH : n;
        }
    }
    if (result == -ETIMEDOUT) {
        serial_puts("[DNS] No answer from ");
        serial_ip(server);
        serial_puts("\n");
    }
    return result;
}

static dns_cache_entry_t *dns_cache_find(const char *name) {
    uint64_t now = network_now_ms();
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        dns_cache_entry_t *e = &dns_cache[i];
        if (e->expires_ms == 0) continue;
        if (now >= e->expires_ms) { e->expires_ms = 0; continue; }
        if (ni_strcmp(e->name, name) == 0) return e;
    }
    return NULL;
}

static void dns_cache_put(const char *name, const ipv4_addr_t *addrs, int count,
                          uint32_t ttl_s) {
    if (ttl_s == 0 || count <= 0) return;
    if (ttl_s > DNS_TTL_MAX_S) ttl_s = DNS_TTL_MAX_S;
    dns_cache_entry_t *slot = &dns_cache[0];
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        if (dns_cache[i].expires_ms == 0) { slot = &dns_cache[i]; break; }
        if (dns_cache[i].expires_ms < slot->expires_ms) slot = &dns_cache[i];
    }
    ni_strcpy(slot->name, name, sizeof(slot->name));
    slot->count = (uint8_t)count;
    for (int i = 0; i < count; i++) slot->addrs[i] = addrs[i];
    slot->expires_ms = network_now_ms() + (uint64_t)ttl_s * 1000u;
}

static void dns_log_result(const char *name, const ipv4_addr_t *addrs, int r,
                           const char *how) {
    serial_puts("[DNS] ");
    serial_puts(name);
    if (r > 0) {
        serial_puts(" -> ");
        serial_ip(addrs[0]);
        if (r > 1) {
            serial_puts(" (+");
            serial_putc((char)('0' + (r - 1)));
            serial_puts(")");
        }
        serial_puts(how);
        serial_puts("\n");
        return;
    }
    switch (r) {
        case -ENOENT:      serial_puts(": no such name or no A record\n"); break;
        case -ETIMEDOUT:   serial_puts(": no server answered\n"); break;
        case -ENETUNREACH: serial_puts(": no configured interface\n"); break;
        default:           serial_puts(": every server failed\n"); break;
    }
}

int dns_resolve_all(const char *name_in, uint32_t name_len, ipv4_addr_t *out,
                    int cap, uint32_t timeout_ms) {
    char name[NX_RESOLVE_MAX_NAME + 1];
    if (!out || cap < 1 || cap > NX_RESOLVE_MAX_ADDRS) return -EINVAL;
    if (timeout_ms < 1 || timeout_ms > NX_RESOLVE_TIMEOUT_MAX) return -EINVAL;

    /* A literal may arrive before validation would accept it as a name */
    if (name_len > 0 && name_len <= 15) {
        char lit[16];
        uint32_t i;
        for (i = 0; i < name_len; i++) lit[i] = name_in[i];
        lit[i] = '\0';
        if (dns_parse_literal(lit, &out[0])) return 1;
    }
    if (dns_normalize_name(name_in, name_len, name) < 0) return -EINVAL;
    if (ni_strcmp(name, "localhost") == 0) {
        out[0].bytes[0] = 127; out[0].bytes[1] = 0; out[0].bytes[2] = 0; out[0].bytes[3] = 1;
        return 1;
    }

    dns_cache_entry_t *hit = dns_cache_find(name);
    if (hit) {
        int n = hit->count < cap ? hit->count : cap;
        for (int i = 0; i < n; i++) out[i] = hit->addrs[i];
        dns_log_result(name, out, n, " (cached)");
        return n;
    }

    net_interface_t *iface = network_default_iface();
    if (!iface) {
        dns_log_result(name, out, -ENETUNREACH, "");
        return -ENETUNREACH;
    }

    ipv4_addr_t found[NX_RESOLVE_MAX_ADDRS];
    uint32_t ttl_s = 0;
    uint64_t deadline = network_now_ms() + timeout_ms;
    int r = -ETIMEDOUT;
    int any_failed = 0;

    for (int i = 0; i < iface->dns_count && i < 3 && r <= 0 && r != -ENOENT; i++) {
        r = dns_ask(iface, iface->dns_servers[i], name, deadline, found,
                    NX_RESOLVE_MAX_ADDRS, &ttl_s);
        if (r == -EIO) any_failed = 1;
    }
    for (dns_server_t *d = dns_servers; d && r <= 0 && r != -ENOENT; d = d->next) {
        if (network_now_ms() >= deadline) break;
        r = dns_ask(iface, d->address, name, deadline, found, NX_RESOLVE_MAX_ADDRS, &ttl_s);
        if (r == -EIO) any_failed = 1;
    }
    if (r == -ETIMEDOUT && any_failed) r = -EIO;

    if (r > 0) {
        dns_cache_put(name, found, r, ttl_s);
        int n = r < cap ? r : cap;
        for (int i = 0; i < n; i++) out[i] = found[i];
        r = n;
    }
    dns_log_result(name, out, r, "");
    return r;
}

int dns_resolve(const char *hostname, ipv4_addr_t *result) {
    if (!hostname || !result) return -1;
    uint32_t len = 0;
    while (hostname[len] && len <= NX_RESOLVE_MAX_NAME + 1) len++;
    return dns_resolve_all(hostname, len, result, 1, 8000) > 0 ? 0 : -1;
}

/* ============ Routing API ============ */

int route_add(ipv4_addr_t dest, ipv4_addr_t mask, ipv4_addr_t gateway,
              net_interface_t *iface, uint32_t metric) {
    route_entry_t *route = (route_entry_t *)kzalloc(sizeof(route_entry_t));
    if (!route) return -1;
    
    route->destination = dest;
    route->netmask = mask;
    route->gateway = gateway;
    route->iface = iface;
    route->metric = metric;
    route->flags = ROUTE_FLAG_UP;
    
    if (gateway.bytes[0] || gateway.bytes[1] || gateway.bytes[2] || gateway.bytes[3]) {
        route->flags |= ROUTE_FLAG_GATEWAY;
    }
    
    route->next = routes;
    routes = route;
    
    serial_puts("[ROUTE] Added: ");
    serial_ip(dest);
    serial_puts("/");
    serial_ip(mask);
    serial_puts("\n");
    
    return 0;
}

route_entry_t *route_lookup(ipv4_addr_t dest) {
    route_entry_t *best = NULL;
    int best_prefix = -1;
    
    route_entry_t *r = routes;
    while (r) {
        if (ip_match(dest, r->destination, r->netmask)) {
            /* Count prefix length */
            int prefix = 0;
            for (int i = 0; i < 4; i++) {
                uint8_t m = r->netmask.bytes[i];
                while (m) { prefix += m & 1; m >>= 1; }
            }
            
            if (prefix > best_prefix) {
                best_prefix = prefix;
                best = r;
            }
        }
        r = r->next;
    }
    
    return best;
}

/* ============ Connection Sharing ============ */

int netinfra_share_connection(net_interface_t *wan, net_interface_t *lan) {
    if (!wan || !lan) return -1;
    
    serial_puts("[NETINFRA] Sharing ");
    serial_puts(wan->name);
    serial_puts(" via ");
    serial_puts(lan->name);
    serial_puts("\n");
    
    nat_enable_forwarding(1);
    nat_enable_masquerade(wan);
    
    /* Set LAN IP */
    ipv4_addr_t lan_ip = {{192, 168, 100, 1}};
    ipv4_addr_t lan_mask = {{255, 255, 255, 0}};
    ipv4_addr_t lan_gw = {{0, 0, 0, 0}};
    
    network_set_ip(lan, lan_ip, lan_mask, lan_gw);
    
    serial_puts("[NETINFRA] Connection sharing active\n");
    return 0;
}

int netinfra_stop_sharing(void) {
    nat_enable_forwarding(0);
    serial_puts("[NETINFRA] Connection sharing stopped\n");
    return 0;
}
