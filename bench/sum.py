# bench/sum.py

import pyperf

from bench.utils import make_time_func, mpz, mysum

runner = pyperf.Runner()
mysum_func = make_time_func(mysum)
for n in [100, 1000]:
    xs = [mpz(i) for i in range(1, n + 1)]
    runner.bench_time_func(f"sum({n})", mysum_func, xs)
