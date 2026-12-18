/* Host socket headers define the oracle. Only initialized address bytes are compared. */
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#else
#define _GNU_SOURCE
#define __APPLE_USE_RFC_3542
#include <sys/socket.h>
#include <sys/uio.h>
#include <netdb.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#endif
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define VAL(key, value) printf("%s %zu\n", key, (size_t)(value))
#define TYPE(key, type) VAL(key ".size", sizeof(type)); VAL(key ".align", _Alignof(type))
#define FIELD(key, type, field) VAL(key, offsetof(type, field))
#define CODE(value) VAL(#value, value)

static void bytes(const char *key, const void *value, size_t len) {
    const unsigned char *p = value;
    printf("%s ", key);
    for (size_t i = 0; i != len; ++i) printf("%02x", p[i]);
    putchar('\n');
}

int main(void) {
    struct sockaddr_in v4 = {0};
    struct sockaddr_in6 v6 = {0};
    const unsigned char ip4[] = {192, 0, 2, 17};
    const unsigned char ip6[] = {32, 1, 13, 184, 0, 1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6};
    const unsigned char port[] = {0x12, 0x34};
#if defined(__APPLE__)
    v4.sin_len = sizeof v4;
    v6.sin6_len = sizeof v6;
#endif
    v4.sin_family = AF_INET;
    v6.sin6_family = AF_INET6;
    memcpy(&v4.sin_port, port, sizeof port);
    memcpy(&v6.sin6_port, port, sizeof port);
    memcpy(&v4.sin_addr, ip4, sizeof ip4);
    memcpy(&v6.sin6_addr, ip6, sizeof ip6);
    TYPE("v4", struct sockaddr_in);
    TYPE("v6", struct sockaddr_in6);
    FIELD("v4.family", struct sockaddr_in, sin_family);
    FIELD("v4.port", struct sockaddr_in, sin_port);
    FIELD("v4.addr", struct sockaddr_in, sin_addr);
    FIELD("v6.family", struct sockaddr_in6, sin6_family);
    FIELD("v6.port", struct sockaddr_in6, sin6_port);
    FIELD("v6.addr", struct sockaddr_in6, sin6_addr);
    FIELD("v6.flow", struct sockaddr_in6, sin6_flowinfo);
    FIELD("v6.scope", struct sockaddr_in6, sin6_scope_id);
    bytes("v4.bytes", &v4, offsetof(struct sockaddr_in, sin_addr) + sizeof(v4.sin_addr));
    bytes("v6.bytes", &v6, sizeof v6);
    unsigned char mapped[16] = {0};
    mapped[10] = mapped[11] = 255;
    memcpy(mapped + 12, ip4, sizeof ip4);
    memcpy(&v6.sin6_addr, mapped, sizeof mapped);
    bytes("mapped.bytes", &v6, sizeof v6);
    TYPE("info", struct addrinfo);
    FIELD("info.addr", struct addrinfo, ai_addr);
    FIELD("info.canon", struct addrinfo, ai_canonname);
    FIELD("info.next", struct addrinfo, ai_next);
#if defined(_WIN32)
    TYPE("iov", WSABUF);
    FIELD("iov.base", WSABUF, buf);
    FIELD("iov.len", WSABUF, len);
    TYPE("msg", WSAMSG);
    FIELD("msg.name", WSAMSG, name);
    FIELD("msg.namelen", WSAMSG, namelen);
    FIELD("msg.iov", WSAMSG, lpBuffers);
    FIELD("msg.iovlen", WSAMSG, dwBufferCount);
    FIELD("msg.control", WSAMSG, Control.buf);
    FIELD("msg.controllen", WSAMSG, Control.len);
    FIELD("msg.flags", WSAMSG, dwFlags);
    TYPE("cmsg", WSACMSGHDR);
    FIELD("cmsg.len", WSACMSGHDR, cmsg_len);
    FIELD("cmsg.level", WSACMSGHDR, cmsg_level);
    FIELD("cmsg.kind", WSACMSGHDR, cmsg_type);
    VAL("cmsg.space", WSA_CMSG_SPACE(4));
    VAL("cmsg.used", WSA_CMSG_LEN(4));
#else
    TYPE("iov", struct iovec);
    FIELD("iov.base", struct iovec, iov_base);
    FIELD("iov.len", struct iovec, iov_len);
    TYPE("msg", struct msghdr);
    FIELD("msg.name", struct msghdr, msg_name);
    FIELD("msg.namelen", struct msghdr, msg_namelen);
    FIELD("msg.iov", struct msghdr, msg_iov);
    FIELD("msg.iovlen", struct msghdr, msg_iovlen);
    FIELD("msg.control", struct msghdr, msg_control);
    FIELD("msg.controllen", struct msghdr, msg_controllen);
    FIELD("msg.flags", struct msghdr, msg_flags);
    TYPE("cmsg", struct cmsghdr);
    FIELD("cmsg.len", struct cmsghdr, cmsg_len);
    FIELD("cmsg.level", struct cmsghdr, cmsg_level);
    FIELD("cmsg.kind", struct cmsghdr, cmsg_type);
    VAL("cmsg.space", CMSG_SPACE(4));
    VAL("cmsg.used", CMSG_LEN(4));
    CODE(EMSGSIZE); CODE(EWOULDBLOCK);
    CODE(O_NONBLOCK); CODE(FD_CLOEXEC); CODE(IP_RECVTOS);
    CODE(IPV6_TCLASS); CODE(IPV6_RECVTCLASS);
#endif
    CODE(MSG_TRUNC); CODE(MSG_CTRUNC);
    CODE(AF_INET); CODE(AF_INET6); CODE(SOL_SOCKET); CODE(SO_SNDBUF); CODE(SO_RCVBUF);
    CODE(IPV6_V6ONLY); CODE(IP_TOS);
    return 0;
}
