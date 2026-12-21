# bench/import.py


import pyperf

from bench.export import cases
from bench.utils import make_time_func, mpz

runner = pyperf.Runner()
mpz_func = make_time_func(mpz)
for c in cases:
    z = eval(c)
    runner.bench_time_func(c, mpz_func, z)
    c = f"-({c})"
    z = -z
    runner.bench_time_func(c, mpz_func, z)
