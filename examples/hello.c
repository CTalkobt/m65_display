// hello.c — a cc45 program for trying m65d run: prints, sums 1..100 into
// a global, and returns 42 (cc45's crt0 leaves main's value at $FD/$FE).
#include <stdio.h>

unsigned int result;

int main(void) {
    unsigned int i;
    printf("HELLO FROM M65DISPLAY\n");
    result = 0;
    for (i = 1; i <= 100; ++i) {
        result += i;
    }
    printf("SUM 1..100 = %u\n", result);
    return 42;
}
