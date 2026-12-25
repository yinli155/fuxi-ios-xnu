/*
 * core.c walks the device tree's graph for WSI (several radios of one Wi-Fi 7 group linked by a
 * bus of their own): the phone has one radio and no such graph, so every walk finds nothing.
 */
#ifndef _LX12_LINUX_OF_GRAPH_H
#define _LX12_LINUX_OF_GRAPH_H

#include <linux/of.h>

static inline struct device_node *
of_graph_get_endpoint_by_regs(const struct device_node *parent, int port, int endpoint)
{
	return (NULL);
}

static inline struct device_node *
of_graph_get_remote_endpoint(const struct device_node *node)
{
	return (NULL);
}

static inline struct device_node *
of_graph_get_port_parent(struct device_node *node)
{
	return (NULL);
}

#endif
