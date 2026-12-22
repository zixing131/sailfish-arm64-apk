// glibc name service for the private Sailfish processes. DNS policy remains with Android.
#include <nss.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <cstdint>

namespace {
struct Socket {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ~Socket() { if (fd >= 0) close(fd); }
    bool readAll(void *p, size_t size) {
        auto dst = static_cast<char *>(p);
        while (size) {
            ssize_t n = recv(fd, dst, size, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            size -= n;
            dst += n;
        }
        return true;
    }
};

struct Addresses {
    unsigned char bytes[16][16] = {};
    int families[16];
    unsigned char count = 0;
    bool query(const char *host) {
        auto path = getenv("SFOS_RESOLVER");
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        auto size = strlen(host);
        if (!path || !size || size > 254 || strlen(path) >= sizeof(addr.sun_path)) return false;
        strcpy(addr.sun_path, path);
        Socket channel;
        if (channel.fd < 0 || connect(channel.fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr))) return false;
        timeval limit{6, 0};
        if (setsockopt(channel.fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit))) return false;
        unsigned char request[255];
        request[0] = size;
        memcpy(request + 1, host, size);
        if (send(channel.fd, request, size + 1, MSG_NOSIGNAL) != ssize_t(size + 1)) return false;
        if (!channel.readAll(&count, 1) || count > 16) return false;
        for (int i = 0; i < count; ++i) {
            unsigned char len;
            if (!channel.readAll(&len, 1) || (len != 4 && len != 16) || !channel.readAll(bytes[i], len)) return false;
            families[i] = len == 4 ? AF_INET : AF_INET6;
        }
        return true;
    }
};

nss_status fail(int *err, int *herr, int why) {
    *err = why;
    *herr = why == ENOENT ? HOST_NOT_FOUND : why == ERANGE ? NETDB_INTERNAL : TRY_AGAIN;
    return why == ENOENT ? NSS_STATUS_NOTFOUND : NSS_STATUS_TRYAGAIN;
}

char *storeName(const char *name, char *&buffer, size_t &size) {
    const auto length = strlen(name) + 1;
    if (length > size) return nullptr;
    const auto padding = -reinterpret_cast<uintptr_t>(buffer + length) % alignof(void *);
    if (size < length + padding) return nullptr;
    auto result = buffer;
    memcpy(result, name, length);
    buffer += length + padding;
    size -= length + padding;
    return result;
}
}

extern "C" nss_status _nss_sfos_gethostbyname4_r(const char *name, gaih_addrtuple **result,
        char *buffer, size_t size, int *err, int *herr, int32_t *ttl) {
    Addresses hosts;
    if (!hosts.query(name)) return fail(err, herr, EAGAIN);
    if (!hosts.count) return fail(err, herr, ENOENT);
    auto canon = storeName(name, buffer, size);
    if (!canon || size < hosts.count * sizeof(gaih_addrtuple)) return fail(err, herr, ERANGE);
    auto items = reinterpret_cast<gaih_addrtuple *>(buffer);
    for (int i = 0; i < hosts.count; ++i) {
        items[i] = {};
        items[i].family = hosts.families[i];
        items[i].name = canon;
        memcpy(items[i].addr, hosts.bytes[i], 16);
        if (i) items[i - 1].next = items + i;
    }
    if (ttl) *ttl = 0;
    *result = items;
    return NSS_STATUS_SUCCESS;
}

extern "C" nss_status _nss_sfos_gethostbyname2_r(const char *name, int family, hostent *result,
        char *buffer, size_t size, int *err, int *herr) {
    Addresses hosts;
    if (!hosts.query(name)) return fail(err, herr, EAGAIN);
    auto canon = storeName(name, buffer, size);
    const size_t len = family == AF_INET ? 4 : 16;
    const size_t pointers = (hosts.count + 2) * sizeof(char *);
    if (!canon || size < pointers + hosts.count * len) return fail(err, herr, ERANGE);
    auto list = reinterpret_cast<char **>(buffer);
    buffer += pointers;
    int count = 0;
    for (int i = 0; i < hosts.count; ++i) if (family == hosts.families[i]) {
        memcpy(buffer, hosts.bytes[i], len);
        list[count++] = buffer;
        buffer += len;
    }
    if (!count) return fail(err, herr, ENOENT);
    list[count] = nullptr;
    result->h_aliases = list + count;
    result->h_name = canon;
    result->h_addrtype = family;
    result->h_length = len;
    result->h_addr_list = list;
    return NSS_STATUS_SUCCESS;
}

extern "C" nss_status _nss_sfos_gethostbyname_r(const char *name, hostent *out, char *buffer,
        size_t size, int *err, int *herr) {
    return _nss_sfos_gethostbyname2_r(name, AF_INET, out, buffer, size, err, herr);
}

__attribute__((constructor)) static void enableSfosResolver() {
    if (getenv("SFOS_RESOLVER")) __nss_configure_lookup("hosts", "sfos");
}
