# bench/pickle.py

from pickle import dumps, loads

import pyperf

from bench.utils import make_time_func, mpz

cases = ["1<<7", "1<<38", "1<<300", "1<<3000", "1<<10000"]
runner = pyperf.Runner()
dumps_func = make_time_func(dumps)
loads_func = make_time_func(loads)
for c in cases:
    i = eval(c)
    m = mpz(i)
    h = f"dumps(mpz({c}))"
    runner.bench_time_func(h, dumps_func, m)
    dp = dumps(m)
    h = f"loads(< ({c}) >)"
    runner.bench_time_func(h, loads_func, dp)
    c = f"-({c})"
    m = -m
    h = f"dumps(mpz({c}))"
    runner.bench_time_func(h, dumps_func, m)
    dm = dumps(m)
    h = f"loads(< ({c}) >)"
    runner.bench_time_func(h, loads_func, dm)
