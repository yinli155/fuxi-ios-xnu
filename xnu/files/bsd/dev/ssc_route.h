#ifndef FUXI_SSC_ROUTE_H
#define FUXI_SSC_ROUTE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define SSC_PORT 0x101u
#define SSC_SERVICE 400u
#define SSC_CTRL 0xfffffffeu
static inline bool ssc_valid_control(uint32_t cmd,uint32_t type,uint32_t from_node,uint32_t from_port,
    uint32_t to_node,uint32_t to_port,uint32_t len,uint32_t owner)
{
    if (from_port!=SSC_CTRL || to_port!=SSC_CTRL || (to_node!=1u && to_node!=0xffffffffu) ||
        (type!=cmd && type!=1u)) return false;
    if (cmd==3u) return len>=4u;
    return (cmd==4u || cmd==5u) && len>=20u && from_node==owner;
}
struct ssc_peer { uint32_t node, port, instance; };
struct ssc_server { uint32_t service, instance, node, port; bool there; };
static inline bool ssc_same(struct ssc_peer a, struct ssc_peer b)
{ return a.node == b.node && a.port == b.port && a.instance == b.instance; }
static inline bool ssc_matches_rx(struct ssc_peer peer, uint32_t node, uint32_t port, uint32_t local)
{ return peer.port && node == peer.node && port == peer.port && local == SSC_PORT; }
/* QRTR NEW/DEL_SERVER: a deletion must name the exact advertised instance and endpoint. */
static inline bool ssc_server_update(struct ssc_server *s, size_t n, bool add, uint32_t svc,
    uint32_t instance, uint32_t node, uint32_t port)
{
    size_t free_slot=n;
    if (!port || port >= SSC_CTRL) return false;
    for (size_t i=0; i<n; ++i) {
        if (!s[i].there) { if (free_slot==n) free_slot=i; continue; }
        if (s[i].node!=node || s[i].port!=port) continue;
        if (!add) {
            if (s[i].service!=svc || s[i].instance!=instance) return false;
            s[i].there=false; return true;
        }
        free_slot=i; break;
    }
    if (!add || free_slot==n) return false;
    s[free_slot]=(struct ssc_server){svc,instance,node,port,true}; return true;
}
static inline void ssc_server_bye(struct ssc_server *s, size_t n, uint32_t node)
{ for (size_t i=0;i<n;++i) if (s[i].there && s[i].node==node) s[i].there=false; }
static inline struct ssc_peer ssc_select(const struct ssc_server *s, size_t n, struct ssc_peer current)
{
    struct ssc_peer first={0};
    for (size_t i=0;i<n;++i) if (s[i].there && s[i].service==SSC_SERVICE) {
        struct ssc_peer p={s[i].node,s[i].port,s[i].instance};
        if (ssc_same(p,current)) return current;
        if (!first.port) first=p;
    }
    return first;
}
#endif
