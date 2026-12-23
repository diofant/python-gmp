# bench/import.py


import pyperf

from bench.utils import make_time_func, mpz

cases = ["1<<7", "(1<<64) + 11", "(1<<129) + 3",
         "(1<<256)+5", "1<<300", "1<<3000", "1<<10000"]
runner = pyperf.Runner()
mpz_func = make_time_func(mpz)
for c in cases:
    z = eval(c)
    runner.bench_time_func(c, mpz_func, z)
    c = f"-({c})"
    z = -z
    runner.bench_time_func(c, mpz_func, z)
