# Copyright (c) 2026, PostgreSQL Global Development Group

# 스트레스 테스트가 다루지 못하는 BufFile과 tuplestore 동작을 검사하고,
# 각각을 semantics-<label>.txt에 T 또는 F로 보고한다.
use strict;
use warnings FATAL => 'all';
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use SpillResult;
use Test::More;

# 세그먼트의 1GB 끝 근처 검사는 spill_stress일 때만 돈다
my $segments =
  ($ENV{PG_TEST_EXTRA} // '') =~ /\bspill_stress\b/ ? 'true' : 'false';

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION test_spill');

my $res = $node->safe_psql(
	'postgres',
	qq{SELECT property || '|' || CASE WHEN holds THEN 'T' ELSE 'F' END
	  FROM test_spill_buffile_semantics($segments)});
my @rows = map { [ split /\|/ ] } split /\n/, $res;

# temp_file_limit을 넘는 put은 어디서 실패하든 저장소를 사용할 수 있는
# 상태로 남긴다
foreach my $case (
	[ 'refused_dump', 'false, false' ],
	[ 'refused_dump_after_trim', 'false, true' ],
	[ 'failed_write', 'true, false' ],
	[ 'failed_write_forward_only', 'true, false, false' ])
{
	my ($ret, $out, $err) = $node->psql('postgres',
		"SELECT test_spill_tuplestore_failed_put($case->[1])");
	my $holds = $ret == 0 && $out eq 't';

	diag("tuplestore_$case->[0]: $err") unless $holds;
	push @rows, [ "tuplestore_$case->[0]_leaves_store", $holds ? 'T' : 'F' ];
}

# 커밋 시점에 스필하지 못하는 holdable 커서는 커밋마다 오류를 한 번 발생시키고,
# 세션의 임시 파일 공간을 해제한다.  다른 임시 파일이 공간을 해제하지 않도록
# 행은 테이블에서 가져온다.
{
	$node->safe_psql('postgres',
			"CREATE TABLE hold_src AS SELECT repeat('x', 1000) AS p\n"
		  . "  FROM generate_series(1, 5000)");
	my $hold = q{BEGIN;
DECLARE c CURSOR WITH HOLD FOR SELECT p FROM hold_src;
COMMIT;
};
	my ($ret, $out, $err) = $node->psql(
		'postgres',
		"SET temp_file_limit = '1MB';\nSET work_mem = '64kB';\n"
		  . $hold
		  . $hold
		  . "SELECT count(*) FROM (SELECT repeat('x', 100) AS p\n"
		  . "  FROM generate_series(1, 5000) ORDER BY 1) s;\n",
		on_error_stop => 0);
	my $nerr = () = $err =~ /temporary file size exceeds "temp_file_limit"/g;
	my $holds =
	  $nerr == 2 && $err !~ /WARNING|FATAL|PANIC/ && $out =~ /^5000$/m;

	diag("holdable_cursor_failed_put: $err") unless $holds;
	push @rows,
	  [ 'holdable_cursor_failed_put_cleans_up', $holds ? 'T' : 'F' ];
}

my $file = SpillResult::write_table('semantics', $node,
	[ 'property', 'holds' ], \@rows);
is($_->[1], 'T', $_->[0]) foreach @rows;
note("results in $file");

$node->stop;
done_testing();
