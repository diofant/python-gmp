# bench/pickle.py

from pickle import dumps, loads

import pyperf

from bench.utils import mpz

cases = ["1<<7", "1<<38", "1<<300", "1<<3000", "1<<10000"]
runner = pyperf.Runner()
for c in cases:
    i = eval(c)
    m = mpz(i)
    h = f"dumps(mpz({c}))"
    runner.bench_func(h, dumps, m)
    dp = dumps(m)
    h = f"loads(< ({c}) >)"
    runner.bench_func(h, loads, dp)
    c = f"-({c})"
    m = -m
    h = f"dumps(mpz({c}))"
    runner.bench_func(h, dumps, m)
    dm = dumps(m)
    h = f"loads(< ({c}) >)"
    runner.bench_func(h, loads, dm)
