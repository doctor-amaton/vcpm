#include <cstdio>
int main() {
#ifdef PLATFORM_WINDOWS
    std::printf("platform: windows\n");
#endif
#ifdef PLATFORM_LINUX
    std::printf("platform: linux\n");
#endif
    return 0;
}
