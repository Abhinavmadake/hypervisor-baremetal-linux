#include <stdio.h>
#include <stdint.h>
int main() {
    long a = 100000000;
    long b = 900000000;
    uint64_t sec = 1;
    uint64_t res = sec * 1000000000ULL + (a - b);
    printf("%llu\n", (unsigned long long)res);
    return 0;
}
