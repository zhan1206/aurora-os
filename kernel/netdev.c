/*
 * netdev.c - Network device abstraction layer implementation
 */
#include "netdev.h"
#include "include/log.h"
#include "include/string.h"
#include "mcs_lock.h"
#include <stdint.h>

static struct net_device *netdev_list = NULL;

/*
 * FIXED (v4.6.0): RPT-§11.3 — the device list was mutated and traversed
 * without any synchronization.  Registration happens during boot, but
 * netdev_find()/netdev_get_first() are called from task context while a
 * late probe could register another device.  A spinlock protects the list
 * (the list is append-only and devices are never unregistered, so a
 * pointer returned by the finders stays valid after the unlock).
 */
static spinlock_t netdev_lock;

int netdev_register(struct net_device *netdev) {
    if (!netdev) return -1;

    spin_lock(&netdev_lock);
    for (struct net_device *it = netdev_list; it; it = it->next) {
        if (strcmp(it->name, netdev->name) == 0) {
            spin_unlock(&netdev_lock);
            log_printf(LOG_LEVEL_ERR,
                       "net: refusing duplicate device name '%s'\n", netdev->name);
            return -1;
        }
    }
    netdev->next = netdev_list;
    netdev_list = netdev;
    spin_unlock(&netdev_lock);

    log_printf(LOG_LEVEL_INFO,
               "net: registered '%s' (mac=%02x:%02x:%02x:%02x:%02x:%02x mtu=%d)\n",
               netdev->name,
               netdev->mac[0], netdev->mac[1], netdev->mac[2],
               netdev->mac[3], netdev->mac[4], netdev->mac[5],
               netdev->mtu);
    return 0;
}

struct net_device *netdev_get_first(void) {
    spin_lock(&netdev_lock);
    struct net_device *first = netdev_list;
    spin_unlock(&netdev_lock);
    return first;
}

struct net_device *netdev_find(const char *name) {
    if (!name) return NULL;
    spin_lock(&netdev_lock);
    struct net_device *found = NULL;
    for (struct net_device *netdev = netdev_list; netdev; netdev = netdev->next) {
        if (strcmp(netdev->name, name) == 0) { found = netdev; break; }
    }
    spin_unlock(&netdev_lock);
    return found;
}

int netdev_send(struct net_device *netdev, const void *data, int len) {
    if (!netdev || !netdev->send || !data) return -1;
    if (len <= 0) return -1;
    return netdev->send(netdev, data, len);
}

int netdev_recv(struct net_device *netdev, void *buf, int max_len) {
    if (!netdev || !netdev->recv || !buf) return -1;
    if (max_len <= 0) return -1;
    return netdev->recv(netdev, buf, max_len);
}