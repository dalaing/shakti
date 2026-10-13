#ifndef SHAKTI_I64BIN_H
#define SHAKTI_I64BIN_H

#include <stdint.h>
#include <math.h>

static inline int i64_pair_promotes(int64_t x, int64_t y) {
    return x == INT64_MIN && y == -1;
}

/* `//` and `%` floor, as in Python: the remainder takes the divisor's sign, so
 * (x // y) * y + x % y = x for ints and floats alike. */
static inline int64_t i64_floordiv(int64_t x, int64_t y) {
    if (!y || i64_pair_promotes(x, y)) return 0;
    int64_t q = x / y;
    return (x % y != 0 && (x < 0) != (y < 0)) ? q - 1 : q;
}

static inline int64_t i64_mod(int64_t x, int64_t y) {
    if (!y || i64_pair_promotes(x, y)) return 0;
    int64_t r = x % y;
    return (r != 0 && (r < 0) != (y < 0)) ? r + y : r;
}

static inline double f64_mod(double x, double y) {
    double r = fmod(x, y);
    if (r == 0) return copysign(0.0, y);
    return (r < 0) != (y < 0) ? r + y : r;
}

#endif
