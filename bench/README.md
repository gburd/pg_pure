# pg_pure benchmarks

A head-to-head timing of pg_pure against the three procedural languages a
PostgreSQL user would compare it with: PL/pgSQL, PL/Python (plpython3u) and
PL/Perl (plperlu).  The point is not a single "faster/slower" verdict but to
show where pg_pure wins, where it loses, and the one cost that dominates its
real-world behavior.

## Running it

On a host with PostgreSQL (plus the plpython3 and plperl packages) and libpure
installed, with pg_pure built and installed:

```sh
psql -f bench/setup.sql          # defines the same workloads in each language
PGBIN=/usr/lib/postgresql/18/bin PORT=5494 bash bench/run.sh
```

`setup.sql` defines the workloads in each language so the comparison is like
for like:

- `fib(n)` - iterative Fibonacci: recursion and small-integer arithmetic, where
  per-call dispatch cost dominates.
- `hsum(n)` - sum of `i*i` returned as numeric: exact-number conversion cost.
- `chol(A, b)` - a symmetric-positive-definite solve over `float8[]`, timed at
  3x3 (`chol`) and at 18x18 (`chol18`, a system stored in the table `chol18`).
  The PL/pgSQL version is a hand-written Cholesky; the pg_pure version calls
  the compiled `gsl::linalg::cholesky_solve`.  (No PL/Python or PL/Perl
  variant: the point is pg_pure's compiled-C path against hand-written SQL.)

## Method

- `warm` is the steady-state cost: a single backend calls the function 200
  times to compile it, then the harness times 20000 calls, median of 7
  interleaved repetitions.  This is the cost once a backend is warm.
- `cold` is the first-call latency: one call in a brand-new connection, which
  includes creating the interpreter and LLVM-compiling the prelude code the
  call reaches, unless the server preloads pg_pure.  Run the harness once with
  and once without `shared_preload_libraries = 'pg_pure'`; the header records
  which.
- Figures are server executor time (`EXPLAIN ANALYZE`), so client round-trip
  and result formatting are excluded.

Each run records its box, instance type, PostgreSQL version, preload, date and
loop size.  `results-2026-11-24.txt` holds a run of 0.12.0 on all three
supported PostgreSQL versions; `results-2026-12-31.txt` a run of 0.12.2 on
PostgreSQL 18 with and without preload.

## What the numbers say (c7i.4xlarge, Debian 13, PG 18, 2026-12-31)

**The first call in a backend is expensive unless the server preloads
pg_pure.**  It creates the interpreter and LLVM-compiles the prelude code it
reaches.  With `pg_pure.using = 'math gsl::linalg'`, as here, that takes about
**9.1 seconds** without preload and **0.3 seconds** with it.  It happens once
per backend: the first call of each further function costs tens of ms.
PL/pgSQL, PL/Python and PL/Perl all start a function in under 15 ms.

**Warm steady state is a mixed result.**

| workload | pg_pure | PL/pgSQL | PL/Python | PL/Perl |
|----------|--------:|---------:|----------:|--------:|
| fib    (us/call) |   8.9 |   4.1 |  1.8 |  2.8 |
| hsum   (us/call) |  91.0 |  17.4 |  4.4 |  3.1 |
| chol   (us/call) |   1.4 |   5.8 |   -  |   -  |
| chol18 (us/call) |   3.8 | 159.6 |   -  |   -  |

- On scalar recursion (`fib`), pg_pure is 2x to 5x slower than the others.
- On exact-number work (`hsum`), pg_pure is far slower: its numbers are exact
  rationals promoted through GMP and converted to `numeric`, which costs more
  than native integer or float arithmetic.
- On the compiled-C path (`chol`), pg_pure is about **4x faster** than a
  hand-written PL/pgSQL Cholesky at 3x3 and about **42x faster** at 18x18:
  the PL/pgSQL solve grows as n^3, while the GSL call is mostly the fixed
  cost of converting the arrays.

The honest summary: pg_pure is not a drop-in speed win.  Its draw is
expressiveness (term rewriting, pattern matching, exact rationals, lazy
streams, symbolic work) and reaching compiled numerical libraries, not raw
per-call throughput.  Where it calls into compiled C it can beat hand-written
SQL by a wide margin; on scalar or exact-number loops it is slower, and
without preload every new backend pays seconds on its first call.

This is a cloud VM with boost, idle states and pinning uncontrolled, so the
verdict is NOISY: the PL/pgSQL rows moved by up to 5% between the November
and December runs.  The cold-call and 18x18 effects are far larger than that.

0.12.0 retracted an earlier "~40x faster than PL/pgSQL" figure for the
Cholesky solve, saying it came from a single warmed call.  That retraction was
wrong about the cause: the 40x came from 300 solves of 5x5 to 18x18 systems,
and the 4x from a 3x3 one.  Both hold at their own sizes; see CHANGELOG
0.12.2 under Retracted.
