#pragma once
struct netif;

// Discover the vbus NIC, set up coherent DMA queues and register it with lwIP.
bool virtio_net_start(netif &interface);
