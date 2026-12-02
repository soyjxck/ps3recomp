/*
 * ps3recomp - <ifaddrs.h> for Nintendo Switch homebrew
 *
 * libnx's BSD sockets have no interface enumeration. getifaddrs fails with
 * ENOSYS (switch_posix.c), which cellNetCtl already treats as "no address".
 */
#ifndef PS3RECOMP_SWITCH_IFADDRS_H
#define PS3RECOMP_SWITCH_IFADDRS_H

#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ifaddrs {
    struct ifaddrs*  ifa_next;
    char*            ifa_name;
    unsigned int     ifa_flags;
    struct sockaddr* ifa_addr;
    struct sockaddr* ifa_netmask;
    struct sockaddr* ifa_dstaddr;
    void*            ifa_data;
};

int  getifaddrs(struct ifaddrs** out);
void freeifaddrs(struct ifaddrs* list);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_IFADDRS_H */
