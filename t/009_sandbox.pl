# t/009_sandbox.pl -- what a pg_pure (trusted) body must not be able to do.
# A leak between functions only shows within one backend, so each attempt and
# the function that looks for its effect run in one session.
use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('sandbox');
$node->init;
$node->append_conf('postgresql.conf', "pg_pure.using = 'math'\n");
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION pg_pure');
$node->safe_psql('postgres',
	q{CREATE FUNCTION peek() RETURNS text LANGUAGE pg_pure AS 'str leaked'});

# Each attempt tries to define the global "leaked"; peek() must not see it.
my %attempt = (
	'closing the parenthesis' => q{'x); leaked = 1; (x'},
	'a bracket on a #! line' => q{E'\n#!(\nx); leaked = 1; (x\n#!)\n'},
	'a comment over the using line' => q{'using math /* ; */ ; leaked = 1; g = (x)'},
	'an unterminated string' => q{E'x + "a\n; leaked = 1; x'},
	'an unterminated comment' => q{'x /* ; leaked = 1; x'},
	'a syntax error before a semicolon' => q{'(x + ; leaked = 1; x)'},
	'a syntax error in a when clause' => q{'x when y = ; leaked = 1; z = x end'},
	'an operator glued to a comment' => q{E'x :://* */ 1); leaked = 1; (x'},
	'lines with a control character' =>
	  q{E'\n\020(chdir "a"\nx); leaked = 1; (x\n\020(chdir "a"))\n'},
	'a second expression' => q{'x; leaked = 1'},
	'a definition alone' => q{'let leaked = 1'},
	'add_vardef' => q{$P$ add_vardef ('[leaked-->1]) $$ x $P$},
	'add_fundef' => q{$P$ add_fundef ('[leaked-->1]) $$ x $P$});
for my $how (sort keys %attempt)
{
	my ($rc, $out) = $node->psql('postgres',
		"CREATE FUNCTION a(x int) RETURNS int LANGUAGE pg_pure AS $attempt{$how};\n"
		  . "SELECT 'a=' || a(1);\nSELECT peek();\nDROP FUNCTION IF EXISTS a(int);",
		on_error_stop => 0);
	like($out, qr/^leaked$/m, "$how does not define a global");
}
my ($rc, $out, $err) = $node->psql('postgres',
	q{CREATE FUNCTION q("x = 0; leaked = 1; g y" int) RETURNS int LANGUAGE pg_pure AS 'y'});
like($err, qr/not a Pure variable name/, 'an argument name cannot carry Pure code');

# "using namespace" would not reach the body, so it is refused, not ignored.
($rc, $out, $err) = $node->psql('postgres',
	q{CREATE FUNCTION q(x int) RETURNS int LANGUAGE pg_pure AS 'using namespace sql; x'});
like($err, qr/may hold only module names/, 'using namespace is refused');

# Raw memory: an integer must never become a pointer.
for my $body ('str (pointerp (pointer 4096))', 'str (pointerp (pointer 4096L))',
	'str (pointerp (pointer_cast "char*" 4096))')
{
	($rc, $out) = $node->psql('postgres',
		"CREATE FUNCTION f() RETURNS text LANGUAGE pg_pure AS \$P\$ $body \$P\$;\n"
		  . "SELECT 'got ' || f();\nDROP FUNCTION f();", on_error_stop => 0);
	unlike($out, qr/^got 1$/m, "$body does not forge a pointer");
}

# An operator or a constant would not be a variable in the parameter list.
for my $name (qw(or true))
{
	($rc, $out, $err) = $node->psql('postgres',
		qq{CREATE FUNCTION q("$name" int) RETURNS int LANGUAGE pg_pure AS '1'});
	like($err, qr/not a Pure variable name/, "an argument cannot be named $name");
}

# Input that is too large is an error, and the session goes on.
my %too_large = (
	'a sum of 10000 terms' => q{'x' || repeat('+x', 10000)},
	'a list nested 20000 deep' => q{repeat('[', 20000) || 'x' || repeat(']', 20000)},
	'a matrix of 2^32 elements' => q{'imatrix (65536,65536)'});
for my $what (sort keys %too_large)
{
	($rc, $out, $err) = $node->psql('postgres',
		"DO \$\$ BEGIN EXECUTE 'CREATE FUNCTION big(x int) RETURNS bytea LANGUAGE pg_pure AS ' "
		  . "|| quote_literal($too_large{$what}); END \$\$;\n"
		  . "SELECT big(1);\nSELECT 'alive';", on_error_stop => 0);
	like($out, qr/^alive$/m, "$what does not end the session");
	like($err, qr/too deep|too large/, "$what is an error");
}

# A finalizer runs when a value is freed, after the call has ended.
$node->safe_psql('postgres',
	q{CREATE FUNCTION fin() RETURNS text LANGUAGE pg_pure AS }
	  . q{$P$ sentry (\_ -> throw "late") "x" $P$});
$node->psql('postgres', 'SELECT fin()');
ok($node->poll_query_until('postgres', 'SELECT true'), 'the server is up');

$node->stop('fast');
unlike(slurp_file($node->logfile), qr/was terminated by signal/, 'no backend crashed');
done_testing();
