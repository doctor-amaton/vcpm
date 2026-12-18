#include <cstdio>
int main() {
#ifdef MARKER_V1
    std::printf("marker on\n");
#else
    std::printf("marker off\n");
#endif
    return 0;
}
