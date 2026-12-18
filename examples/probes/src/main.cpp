#include <cstdio>
#include "vcpm_config.h"
static const char* st(bool on) { return on ? "on" : "off"; }
int main() {
#ifdef HAVE_SYS_EPOLL_H
    std::printf("HAVE_SYS_EPOLL_H:%s\n", st(true));
#else
    std::printf("HAVE_SYS_EPOLL_H:%s\n", st(false));
#endif
#ifdef HAVE_MEMFD_CREATE
    std::printf("HAVE_MEMFD_CREATE:%s\n", st(true));
#else
    std::printf("HAVE_MEMFD_CREATE:%s\n", st(false));
#endif
#ifdef HAVE_AVX2
    std::printf("HAVE_AVX2:%s\n", st(true));
#else
    std::printf("HAVE_AVX2:%s\n", st(false));
#endif
    return 0;
}
