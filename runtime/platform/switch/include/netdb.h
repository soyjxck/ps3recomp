/*
 * ps3recomp - <netdb.h> for Nintendo Switch homebrew
 *
 * The byte-order functions (htons and its family) come with <netinet/in.h>
 * on the desktops, and code written there counts on it. libnx has them in
 * <arpa/inet.h> alone.
 */
#ifndef PS3RECOMP_SWITCH_NETDB_H
#define PS3RECOMP_SWITCH_NETDB_H

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include_next <netdb.h>

#endif /* PS3RECOMP_SWITCH_NETDB_H */
