-- an installation from 0.1, which granted the language to PUBLIC, loses that
-- grant on update
CREATE EXTENSION pg_pure VERSION '0.1';
SELECT has_language_privilege('public', 'pg_pure', 'USAGE') AS public_usage;
ALTER EXTENSION pg_pure UPDATE;
SELECT extversion FROM pg_extension WHERE extname = 'pg_pure';

-- no role but a superuser may write pg_pure functions until granted
CREATE ROLE regress_pure_user;
GRANT CREATE ON SCHEMA public TO regress_pure_user;
SET ROLE regress_pure_user;
CREATE FUNCTION tnogrant() RETURNS int LANGUAGE pg_pure AS '1';
RESET ROLE;
GRANT USAGE ON LANGUAGE pg_pure TO regress_pure_user;
SET ROLE regress_pure_user;
CREATE FUNCTION tgrant() RETURNS int LANGUAGE pg_pure AS '1';
SELECT tgrant();
RESET ROLE;
DROP FUNCTION tgrant();
REVOKE USAGE ON LANGUAGE pg_pure FROM regress_pure_user;
REVOKE CREATE ON SCHEMA public FROM regress_pure_user;
DROP ROLE regress_pure_user;
SELECT has_language_privilege('public', 'pg_pure', 'USAGE') AS public_usage;

-- pg_pure is the TRUSTED language: a non-superuser may create functions, and
-- the sandbox (libpure --safe, armed) stops a body escaping the language.

-- a normal trusted function works
CREATE FUNCTION tmul(x int, y int) RETURNS int LANGUAGE pg_pure AS 'x*y+1';
SELECT tmul(6, 7);

-- exact bigint / numeric, same as pg_pureu
CREATE FUNCTION tfact(n int) RETURNS numeric LANGUAGE pg_pure AS 'foldl (*) 1L (1..n)';
SELECT tfact(20);

-- a vetted module on the allowlist (math, loaded by default) is usable
CREATE FUNCTION thalf(x numeric) RETURNS numeric LANGUAGE pg_pure AS 'using math; x/2';
SELECT thalf(5);

-- SPI works in the trusted language too
CREATE TABLE tt (k int);
INSERT INTO tt VALUES (10), (20), (30);
CREATE FUNCTION tsum() RETURNS int LANGUAGE pg_pure AS
  'foldl (+) 0 (sql::query "SELECT k FROM tt")';
SELECT tsum();

-- Parameterized SPI works in the armed trusted interpreter too (values go as
-- Datums, never spliced): sum of tt rows at or above a bound.
CREATE FUNCTION tparam(lo int) RETURNS int LANGUAGE pg_pure AS
  'foldl (+) 0 (sql::query ("SELECT k FROM tt WHERE k >= $1", [lo]))';
SELECT tparam(20);                       -- 20 + 30 = 50

-- NULL and the sql namespace behave as in pg_pureu
CREATE FUNCTION tnull(x int) RETURNS int LANGUAGE pg_pure AS
  'case x of sql::null = -1; _ = x end';
SELECT tnull(NULL), tnull(5);

-- --- the sandbox refuses every route out of the language ---------------
-- Each of these must raise an SQL ERROR (not crash the backend), and a normal
-- call must still work afterward.

-- an extern declaration is refused at compile time
CREATE FUNCTION textern(x int) RETURNS int LANGUAGE pg_pure AS
  'x with f = extern int system(char*) end';
SELECT tmul(2, 2);   -- backend survived

-- eval is refused
CREATE FUNCTION teval(x int) RETURNS int LANGUAGE pg_pure AS 'eval "1+1"';
SELECT teval(1);
SELECT tmul(2, 2);

-- a dangerous prelude function (exit) never bound, so a call to it does not
-- terminate the backend; it is an unevaluated normal form, rejected as a type
-- mismatch, and the session keeps working
CREATE FUNCTION texit(x int) RETURNS int LANGUAGE pg_pure AS 'exit 1';
SELECT texit(1);
SELECT tmul(2, 2);   -- the backend is still alive

-- malloc is likewise unavailable: in safe mode it never binds to C, so
-- "malloc 8" stays the unevaluated symbol (str shows "malloc 8", not a
-- #<pointer ...>), proving no allocation happened. The backend survives.
CREATE FUNCTION tmalloc(x int) RETURNS text LANGUAGE pg_pure AS 'str (malloc 8)';
SELECT tmalloc(1);
SELECT tmul(2, 2);

-- using a native module (lib:) is refused at compile time
CREATE FUNCTION tnative(x int) RETURNS int LANGUAGE pg_pure AS
  'using "lib:nonesuch"; x';

-- using a module not on the allowlist is refused at compile time
CREATE FUNCTION tsys(x int) RETURNS int LANGUAGE pg_pure AS 'using system; x';
SELECT tmul(2, 2);   -- still alive after all of the above

-- a body that tries to escape its parentheses and define a top-level rule is
-- refused at compile time, so it cannot leak interpreter state to another
-- function in the same backend. The companion read below confirms nothing
-- leaked.
CREATE FUNCTION tescape(x int) RETURNS int LANGUAGE pg_pure AS
  '0); leaked = 999; (0';
CREATE FUNCTION treadleak(x int) RETURNS text LANGUAGE pg_pure AS 'str leaked';
SELECT treadleak(1);   -- "leaked", unbound: the escape never ran
-- an escape that closes a with-block and then defines a global is refused too
CREATE FUNCTION tescape2(x int) RETURNS int LANGUAGE pg_pure AS
  '0) end; leaked2 = 1; __z a = a when a = (0';
SELECT tmul(2, 2);   -- still alive

-- float8[] matrices in the trusted language, and the headline use case: a
-- Cholesky solve of a small SPD system A x = b, written in pure Pure. This is
-- the shape pg.ddx.io's commit_model_solve needs. A x = b with
-- A = [[4,12,-16],[12,37,-43],[-16,-43,98]] (SPD), b = [1,2,3].
CREATE FUNCTION chol_solve(a float8[], b float8[]) RETURNS float8[] LANGUAGE pg_pure AS $PURE$
using math;
mk xs with
  n = #b;
  am = [[a!(i,j) | j=0..n-1] | i=0..n-1];
  bl = [b!j | j=0..n-1];
  l = foldl (\prev i -> prev + [buildrow prev i]) [] (0..n-1);
  buildrow prev i = foldl (\row j -> row + [entry prev row i j]) [] (0..i);
  entry prev row i j = if i==j then sqrt ((am!i)!i - foldl (+) 0.0 [(row!k)*(row!k) | k=0..i-1])
                       else ((am!i)!j - foldl (+) 0.0 [(row!k)*((prev!j)!k) | k=0..j-1]) / ((prev!j)!j);
  y = foldl (\acc i -> acc + [(bl!i - foldl (+) 0.0 [((l!i)!k)*(acc!k) | k=0..i-1]) / ((l!i)!i)]) [] (0..n-1);
  xs = foldl (\acc i -> setnth acc i ((y!i - foldl (+) 0.0 [((l!k)!i)*(acc!k) | k=i+1..n-1]) / ((l!i)!i))) [0.0|_=1..n] (reverse (0..n-1));
  setnth ys i v = [if j==i then v else ys!j | j=0..#ys-1];
  mk zs = {z | z = zs};
end
$PURE$;
SELECT ARRAY(SELECT round(v::numeric, 10) FROM unnest(
  chol_solve(ARRAY[[2.0,0,0],[0,2,0],[0,0,2]]::float8[], ARRAY[2.0,4,6]::float8[])
) v) AS diagonal_solve;
-- round the SPD solve so the expected output is stable across libm versions
SELECT ARRAY(SELECT round(v::numeric, 10) FROM unnest(
  chol_solve(ARRAY[[4.0,12,-16],[12,37,-43],[-16,-43,98]]::float8[], ARRAY[1.0,2,3]::float8[])
) v);

-- The fast path: the same SPD solve through gsl::linalg::cholesky_solve, a
-- compiled C routine (~40x faster than a pure-Pure solve, and than PL/pgSQL).
-- gsl::linalg is pre-loaded and allow-listed by the DBA via pg_pure.using
-- (set to 'math gsl::linalg' for this suite), so a trusted body may call it
-- directly. A trusted body may NOT pull in an arbitrary module with "using"
-- itself; that is the DBA's decision.
CREATE FUNCTION chol_solve_gsl(a float8[], b float8[]) RETURNS float8[]
  LANGUAGE pg_pure AS $$ gsl::linalg::cholesky_solve a b $$;
SELECT ARRAY(SELECT round(v::numeric, 10) FROM unnest(
  chol_solve_gsl(ARRAY[[4.0,12,-16],[12,37,-43],[-16,-43,98]]::float8[], ARRAY[1.0,2,3]::float8[])
) v) AS gsl_solve;
-- an empty system is an error, not the end of the backend
SELECT chol_solve_gsl('{}', '{}');
-- the gsl solve and the pure-Pure solve agree
SELECT (SELECT round(max(abs(g[i]-p[i]))::numeric, 12)
        FROM generate_subscripts(g, 1) i) AS gsl_vs_pure_maxdiff
FROM (SELECT
   chol_solve_gsl(ARRAY[[4.0,12,-16],[12,37,-43],[-16,-43,98]]::float8[], ARRAY[1.0,2,3]::float8[]) g,
   chol_solve(ARRAY[[4.0,12,-16],[12,37,-43],[-16,-43,98]]::float8[], ARRAY[1.0,2,3]::float8[]) p
) t;

-- set-returning functions work in the armed trusted interpreter too
CREATE FUNCTION trange(lo int, hi int) RETURNS SETOF int LANGUAGE pg_pure AS 'lo..hi';
SELECT trange(3, 6);                      -- 3,4,5,6
SELECT sum(x) FROM trange(1, 100) AS x;   -- 5050
