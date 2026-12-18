#include <cstdio>
extern "C" int add_asm(int a, int b);
int main() { std::printf("asm %d\n", add_asm(20, 22)); return 0; }
