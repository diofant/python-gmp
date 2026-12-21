# bench/mul.py

from operator import mul

import pyperf

from bench.utils import make_time_func, mpz

cases = ["1<<7", "1<<38", "(1<<129) + 3", "1<<300", "1<<3000"]
runner = pyperf.Runner()
mul_func = make_time_func(mul)
for v in cases:
    i = eval(v)
    bn = '("'+v+'")**2'
    x = mpz(i)
    # make y != x to avoid a quick mpn_sqr() path on gmp/flint
    y = mpz(i + 1)
    runner.bench_time_func(bn, mul_func, x, y)
