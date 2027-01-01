# t/008_nesting.pl -- SQL run by a body can call pg_pure again, in either
# language.  The inner call must not disturb the outer one: not its
# interpreter, its streams, its saved plans, or its own compiled code.  Also
# covers errors raised by SQL that a body catches.
use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('nesting');
$node->init;
$node->append_conf('postgresql.conf', "pg_pure.using = 'math'\n");
$node->start;
$node->safe_psql('postgres', "CREATE EXTENSION $_") for qw(pg_pure pg_pureu);

sub fn
{
	my ($sig, $lang, $body) = @_;
	$node->safe_psql('postgres',
		"CREATE FUNCTION $sig LANGUAGE $lang AS \$P\$ $body \$P\$");
}

sub result { return $node->safe_psql('postgres', "SELECT $_[0]"); }

# --- a trusted body stays in the trusted interpreter -----------------------
fn('u_ok(x int) RETURNS int', 'pg_pureu', 'x+1');
fn('u_err() RETURNS int', 'pg_pureu', 'throw "inner"');
fn('t_ok() RETURNS text', 'pg_pure',
	'sql::query "SELECT u_ok(1)" $$ str (eval "1+1")');
fn('t_err() RETURNS text', 'pg_pure',
	'catch (\_ -> []) (sql::query "SELECT u_err()") $$ str (eval "1+1")');
for my $f (qw(t_ok t_err))
{
	my ($rc, $out, $err) = $node->psql('postgres', "SELECT $f()");
	like($err, qr/safe_mode_violation/,
		"$f: eval is still refused after a nested pg_pureu call");
}

# --- each interpreter has its own symbols -----------------------------------
fn('u_null() RETURNS int', 'pg_pureu', 'sql::null');
fn('t_null() RETURNS int', 'pg_pure', 'sql::null');
is(result('u_null() IS NULL, t_null() IS NULL, u_null() IS NULL'), 't|t|t',
	'sql::null is NULL in both languages in one session');

# --- a Pure exception must not skip PostgreSQL's cleanup --------------------
# Each case ends with an ERROR, which would jump to a dead frame otherwise.
fn('lazy_boom() RETURNS SETOF int', 'pg_pure',
	'f 1 with f n = n : (if n>2 then throw "boom" else f (n+1)) & end');
fn('outer_boom() RETURNS text', 'pg_pure',
	'catch (\_ -> "caught") (str (sql::query "SELECT * FROM lazy_boom()"))');
fn('deep() RETURNS int', 'pg_pure',
	'f 0 with f n = 1 + f (n + #(sql::query "SELECT 1, 2")) end');
fn('many() RETURNS int', 'pg_pure',
	'#(sql::query "SELECT g, g+1 FROM generate_series(1,3000000) g")');
fn('stubborn() RETURNS int', 'pg_pure',
	'catch (\_ -> 1) (sql::exec "SELECT pg_sleep(60)") $$ 2');
my $after = "\nRESET statement_timeout;\nSELECT 1/0;\nSELECT 'alive';";
for my $case (
	[ 'a lazy set that throws under a handler', 'SELECT outer_boom()', qr/division by zero/ ],
	[ 'SQL at the bottom of a runaway recursion', 'SELECT deep()', qr/stack_fault/ ],
	[ 'a cancel while rows convert', 'SET statement_timeout = 1000; SELECT many()',
		qr/statement timeout/ ],
	[ 'a cancel the body catches', 'SET statement_timeout = 1000; SELECT stubborn()',
		qr/statement timeout/ ])
{
	my ($rc, $out, $err) = $node->psql('postgres', "$case->[1];$after", on_error_stop => 0);
	like($err, $case->[2], "$case->[0]: the error is reported");
	like($out, qr/^alive$/m, "$case->[0]: the session goes on");
}

# --- streams ---------------------------------------------------------------
fn('same(x int) RETURNS int', 'pg_pureu', 'x');
fn('nested_stream() RETURNS int', 'pg_pureu',
	'foldl (\a k -> sql::exec ("SELECT same($1::int)", [k]) $$ a+k) 0 '
	  . '(sql::stream "SELECT g FROM generate_series(1,300) g")');
is(result('nested_stream()'), '45150', 'a nested call leaves the outer stream open');
fn('caught() RETURNS text', 'pg_pureu',
	'catch (\(sql::error st _) -> st) (str (list (sql::stream "SELECT 1/0")))');
is(result('caught()'), '22012', 'a body can catch an error raised by a stream');

fn('skips() RETURNS text', 'pg_pureu',
	'catch (\(sql::error st _) -> st) (next s) when s = sql::stream '
	  . '"SELECT CASE WHEN g = 70 THEN ARRAY[NULL]::float8[] END FROM generate_series(1,200) g"; '
	  . 'r = catch (\_ -> 0) (#list s) end with next s = str (#list s) end');
is(result('skips()'), '24000', 'a stream does not skip the rows of a failed fetch');

# --- statements without rows, and rows mixing types ------------------------
$node->safe_psql('postgres', 'CREATE TABLE t (a int)');
fn('no_rows() RETURNS text', 'pg_pure', 'str (sql::query "INSERT INTO t VALUES (1)")');
is(result('no_rows()'), '[]', 'sql::query on a statement that returns no rows');
fn('mixed(a text, b numeric, c text) RETURNS text', 'pg_pureu',
	'a + " " + str b + " " + c');
is(result("string_agg(mixed('left'||g, 2.5, 'right'||g), ',') FROM generate_series(1,3) g"),
	'left1 5L%2L right1,left2 5L%2L right2,left3 5L%2L right3',
	'a text argument survives the conversion of a fractional numeric');

# --- code and plans replaced while in use ----------------------------------
fn('self() RETURNS int', 'pg_pureu',
	q{sql::exec "CREATE OR REPLACE FUNCTION self() RETURNS int LANGUAGE pg_pureu AS '2'" }
	  . '$$ foldl (+) 0 (1..1000)');
is($node->safe_psql('postgres', "SELECT self();\nSELECT self();"),
	"500500\n2", 'a function can replace itself while it runs');
fn('fill(x int) RETURNS int', 'pg_pureu',
	'do (\i -> sql::exec ("SELECT $1::int + " + str i, [i])) (1..140) $$ x');
fn('evicts() RETURNS text', 'pg_pureu',
	'str (sql::query ("SELECT fill($1::int)", [1]))');
is(result('evicts()'), '[1]', 'a running plan is not evicted from the plan cache');

# --- DO blocks, procedures, sets -------------------------------------------
my ($rc, $out, $err) = $node->psql('postgres',
	q{DO LANGUAGE pg_pureu $P$ sql::exec "DO LANGUAGE pg_pureu 'sql::notice \"in\"'" $P$});
is(() = $err =~ /NOTICE:  in/g, 1, 'a DO block inside a DO block runs once');
$node->safe_psql('postgres',
	'CREATE PROCEDURE p() LANGUAGE pg_pureu AS $P$ sql::exec "INSERT INTO t VALUES (2)" $P$');
$node->safe_psql('postgres', 'CALL p()');
is(result('count(*) FROM t WHERE a = 2'), '1', 'a procedure runs');
fn('lazy() RETURNS SETOF int', 'pg_pure',
	'f 1 with f n = n : (if n>2 then throw "boom" else f (n+1)) & end');
($rc, $out, $err) = $node->psql('postgres', 'SELECT lazy()');
like($err, qr/uncaught exception: "boom"/, 'a set whose lazy tail throws is an error');

$node->stop('fast');
unlike(slurp_file($node->logfile), qr/was terminated by signal/, 'no backend crashed');
done_testing();
