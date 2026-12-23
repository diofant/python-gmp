# bench/export.py


import pyperf

from bench.utils import make_time_func, mpz

cases = ["1<<7", "(1<<64) + 11", "(1<<129) + 3",
         "(1<<256)+5", "1<<300", "1<<3000", "1<<10000"]
runner = pyperf.Runner()
int_func = make_time_func(int)
for c in cases:
    z = eval(c)
    mz = mpz(z)
    runner.bench_time_func(c, int_func, mz)
    c = f"-({c})"
    mz = -mz
    runner.bench_time_func(c, int_func, mz)
