/* marvin_u32_unwrap: a 32-bit counter read periodically is accumulated into 64 bits across wraps. */
#include "marvin_u32_unwrap.h"

#include <stdio.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    marvin_u32_unwrap_t u = { 0 };
    marvin_u32_unwrap_feed(&u, 1000);
    CHECK(u.total == 0);
    marvin_u32_unwrap_feed(&u, 5000);
    CHECK(u.total == 4000);

    /* a wrap between two reads */
    marvin_u32_unwrap_feed(&u, 0xFFFFFF00u);
    marvin_u32_unwrap_feed(&u, 0x00000100u);
    CHECK(u.total == 0xFFFFFF00ull - 1000 + 0x200);

    /* 48 MHz for 300 s, read each second: 14.4 G cycles, wrapped three times */
    marvin_u32_unwrap_t v = { 0 };
    uint64_t real = 12345;
    marvin_u32_unwrap_feed(&v, (uint32_t)real);
    for (int s = 0; s < 300; s++) {
        real += 48000000u;
        marvin_u32_unwrap_feed(&v, (uint32_t)real);
    }
    CHECK(v.total == 300ull * 48000000u);
    CHECK(v.total > 0xFFFFFFFFull * 3);

    /* unchanged reading: no progress */
    uint64_t t = v.total;
    marvin_u32_unwrap_feed(&v, (uint32_t)real);
    CHECK(v.total == t);

    if (fails)
        return 1;
    printf("test_marvin_u32_unwrap: OK\n");
    return 0;
}
