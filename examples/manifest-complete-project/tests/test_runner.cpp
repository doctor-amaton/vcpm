#include <cstdio>
#include "mathlib/math.h"
int main() {
    std::printf("math ok\n");
    return math_add(1, 2) == 3 ? 0 : 1;
}
