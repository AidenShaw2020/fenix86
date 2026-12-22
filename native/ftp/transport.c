/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Raw lwIP transport. Only the pre-guest loop owns the NIC. */
#include "transport.h"
#include "ne2000.h"
#include "lwip/init.h"
#include "lwip/tcp.h"
#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"

static struct netif link;
static const NE2000Host *nic;
static uint8_t mac[6];
static bool initialized, online;
static uint32_t seed;
static uint32_t requested;

void bare_net_card(NE2000State *card) { nic = ne2000_boot_host(card, mac); }
u32_t sys_now(void) { return (u32_t)(bare_time_us() / 1000); }
uint32_t bare_net_rand(void)
{
    seed ^= (uint32_t)bare_time_us();
    return seed = 1664525u * seed + 1013904223u;
}

static err_t transmit(struct netif *iface, struct pbuf *p)
{
    uint8_t buf[1536];
    (void)iface;
    if (p->tot_len > sizeof(buf)) return ERR_BUF;
    pbuf_copy_partial(p, buf, p->tot_len, 0);
    return nic->send(nic->ctx, buf, p->tot_len) == NE2000_TX_ACCEPTED ? ERR_OK : ERR_IF;
}

static err_t setup_link(struct netif *iface)
{
    iface->name[0] = 'b';
    iface->name[1] = '8';
    iface->mtu = 1500;
    iface->hwaddr_len = 6;
    memcpy(iface->hwaddr, mac, 6);
    iface->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    iface->output = etharp_output;
    iface->linkoutput = transmit;
    return ERR_OK;
}

void bare_net_poll(void)
{
    if (!online) return;
    for (unsigned i = 0; i < 32; ++i) {
        uint8_t buf[1536];
        int n = nic->poll(nic->ctx, buf, sizeof(buf));
        if (n <= 0 || (unsigned)n > sizeof(buf)) break;
        struct pbuf *p = pbuf_alloc(PBUF_RAW, n, PBUF_POOL);
        if (!p) break;
        if (pbuf_take(p, buf, n) != ERR_OK || link.input(p, &link) != ERR_OK)
            pbuf_free(p);
    }
    sys_check_timeouts();
}

bool extras_net_begin(void)
{
    if (!nic || online) return false;
    if (!initialized) { lwip_init(); initialized = true; }
    memset(&link, 0, sizeof(link));
    if (!netif_add(&link, NULL, NULL, NULL, NULL, setup_link, ethernet_input)) return false;
    netif_set_default(&link);
    netif_set_up(&link);
    netif_set_link_up(&link);
    online = true;
    return true;
}

void extras_net_end_dhcp(void)
{
    if (online && netif_dhcp_data(&link)) {
        dhcp_release_and_stop(&link);
        dhcp_cleanup(&link);
    }
}
void extras_net_end(void)
{
    if (!online) return;
    netif_set_down(&link);
    netif_remove(&link);
    online = false;
}
bool extras_net_dhcp(void) { requested = sys_now(); return dhcp_start(&link) == ERR_OK; }
bool extras_net_pxe_lease(ExtrasConfig *out) { (void)out; return false; }
int extras_net_lease(ExtrasConfig *out)
{
    if (!dhcp_supplied_address(&link)) return sys_now() - requested > 30000 ? -1 : 0;
    memcpy(out->ip, netif_ip4_addr(&link), 4);
    memcpy(out->gateway, netif_ip4_gw(&link), 4);
    memcpy(out->mask, netif_ip4_netmask(&link), 4);
    return 1;
}

static void failed(void *arg, err_t err)
{
    ExtrasSocket *s = arg;
    (void)err;
    if (s->listener) { s->pending = NULL; return; }
    s->failed = true;
    s->tcp = NULL;
}

/* A client can send in the very same poll that accepted it. Let lwIP
 * retain those packets until the application has claimed the socket. */
static err_t pending_input(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)arg; (void)pcb; (void)err;
    return p ? ERR_MEM : ERR_OK;
}

static err_t incoming(void *arg, struct tcp_pcb *pcb, err_t err)
{
    ExtrasSocket *s = arg;
    if (!pcb) return ERR_VAL;
    if (err || s->pending) { tcp_abort(pcb); return ERR_ABRT; }
    s->pending = pcb;
    tcp_arg(pcb, s);
    tcp_recv(pcb, pending_input);
    tcp_err(pcb, failed);
    return ERR_OK;
}

bool extras_net_listen(ExtrasSocket *s, const ExtrasConfig *cfg, uint16_t port)
{
    if (!online || s->tcp) return false;
    if (!cfg->dhcp && ip4_addr_isany_val(*netif_ip4_addr(&link))) {
        ip4_addr_t ip, mask, gw;
        memcpy(&ip, cfg->ip, 4);
        memcpy(&mask, cfg->mask, 4);
        memcpy(&gw, cfg->gateway, 4);
        netif_set_addr(&link, &ip, &mask, &gw);
    }
    struct tcp_pcb *pcb = tcp_new();
    if (!pcb) return false;
    ip_set_option(pcb, SOF_REUSEADDR);
    if (tcp_bind(pcb, netif_ip4_addr(&link), port) || !(s->tcp = tcp_listen(pcb))) {
        tcp_abort(pcb);
        return false;
    }
    s->listener = true;
    tcp_arg(s->tcp, s);
    tcp_accept(s->tcp, incoming);
    return true;
}

static err_t receive(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    ExtrasSocket *s = arg;
    (void)pcb;
    if (err) return err;
    if (!p) { s->fin = true; return ERR_OK; }
    if (s->input) {
        if ((unsigned)s->input->tot_len + p->tot_len > TCP_WND) return ERR_MEM;
        pbuf_cat(s->input, p);
    } else s->input = p;
    return ERR_OK;
}

bool extras_net_wait_client(ExtrasSocket *s) { return s->tcp != NULL; }
bool extras_net_accept(ExtrasSocket *s, ExtrasSocket *c, uint8_t *peer)
{
    if (!s->pending || c->tcp) return false;
    c->tcp = s->pending;
    c->fin = c->tcp->state == CLOSE_WAIT;
    s->pending = NULL;
    memcpy(peer, &c->tcp->remote_ip, 4);
    tcp_arg(c->tcp, c);
    tcp_recv(c->tcp, receive);
    tcp_err(c->tcp, failed);
    return true;
}

static void detach(ExtrasSocket *s)
{
    struct tcp_pcb *pcb = s->tcp;
    s->tcp = NULL;
    tcp_arg(pcb, NULL);
    if (s->listener) tcp_accept(pcb, NULL);
    else { tcp_recv(pcb, NULL); tcp_err(pcb, NULL); }
    if (tcp_close(pcb) != ERR_OK) tcp_abort(pcb);
}

void extras_net_drop(ExtrasSocket *s)
{
    if (s->pending) tcp_abort(s->pending);
    if (s->tcp) detach(s);
    if (s->input) pbuf_free(s->input);
    memset(s, 0, sizeof(*s));
}
EFI_STATUS extras_net_receive(ExtrasSocket *s, void *buffer, unsigned length)
{
    if (!s->tcp || s->failed) return -1;
    s->rx_packet.dst = buffer;
    s->rx_packet.len = length;
    s->rx.done.status = 1;
    return 0;
}
bool extras_net_send(ExtrasSocket *s, void *buffer, unsigned length)
{
    if (!s->tcp || length > tcp_sndbuf(s->tcp) ||
        tcp_write(s->tcp, buffer, length, TCP_WRITE_FLAG_COPY) != ERR_OK) return false;
    tcp_output(s->tcp);
    return true;
}
bool extras_net_finish(ExtrasSocket *s) { return s->tcp != NULL; }
bool extras_net_done(ExtrasSocket *s, const Completion *token)
{
    if (s->failed || !s->tcp) {
        s->rx.done.status = s->tx.done.status = s->close.done.status = -1;
        return true;
    }
    if (token != &s->rx.done)
        return !s->tcp->unsent && !s->tcp->unacked;
    if (!s->input) {
        if (!s->fin) return false;
        s->rx.done.status = EFI_ERR(104);
        return true;
    }
    unsigned n = pbuf_copy_partial(s->input, s->rx_packet.dst, s->rx_packet.len, s->offset);
    s->offset += n;
    tcp_recved(s->tcp, n);
    if (s->offset == s->input->tot_len) {
        pbuf_free(s->input);
        s->input = NULL;
        s->offset = 0;
    }
    s->rx_packet.len = n;
    s->rx.done.status = 0;
    return true;
}
