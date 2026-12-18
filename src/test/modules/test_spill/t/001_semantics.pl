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
	  FROM test_spill_buffile_semantics($segments)
	  UNION ALL
	  SELECT property || '|' || CASE WHEN holds THEN 'T' ELSE 'F' END
	  FROM test_spill_tuplestore_buffers()});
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

# 커밋 시점에 넘치지 못하는 holdable 커서는 커밋마다 오류를 한 번
# 발생시키고, 세션의 임시 파일 공간을 해제한다.  다른 임시 파일이 공간을
# 해제하지 않도록 행은 테이블에서 가져온다.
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

# 커밋 시점에 temp_file_limit에 들어맞는 것이 마지막 블록들이 아직 버퍼에
# 있기 때문일 뿐인 holdable 커서는, 그 블록들을 내려쓰는 FETCH에서 한 번
# 실패하고 그 뒤로는 실행할 수 없다.  실패하는 한도는 빌드에 따라 다르므로,
# 한 블록씩 차이 나는 한도들을 시도한다.
{
	my ($seen, $holds) = (0, 1);

	for (my $limit = 880; $limit <= 1120; $limit += 8)
	{
		my ($ret, $out, $err) = $node->psql(
			'postgres',
			"SET temp_file_limit = '${limit}kB';\nSET work_mem = '64kB';\n"
			  . "SET temp_file_extra_buffers = 1;\n"
			  . "BEGIN;\nDECLARE c CURSOR WITH HOLD FOR\n"
			  . "  SELECT p FROM hold_src LIMIT 1000;\nCOMMIT;\n"
			  . "FETCH 20 FROM c;\n" x 50
			  . "CLOSE c;\n",
			on_error_stop => 0);
		my $nerr = () =
		  $err =~ /temporary file size exceeds "temp_file_limit"/g;
		my $norun = () = $err =~ /portal "c" cannot be run/g;
		my $nrows = () = $out =~ /^x+$/mg;

		# 커밋이 실패하는 동안은 한도가 너무 낮고, 모든 행이 돌아오면
		# 충분히 높다
		next if $err =~ /cursor "c" does not exist/ && $nerr == 1;
		last if $err eq '' && $nrows == 1000;
		$seen++;
		next
		  if $nerr == 1
		  && $norun >= 1
		  && $norun + $nrows / 20 == 49
		  && $err !~ /WARNING|FATAL|PANIC|does not exist/;
		diag("holdable_cursor_failed_fetch at ${limit}kB: $err");
		$holds = 0;
	}
	diag("holdable_cursor_failed_fetch: no limit fails a FETCH") unless $seen;
	push @rows,
	  [
		'holdable_cursor_failed_fetch_ends_cursor',
		$seen && $holds ? 'T' : 'F'
	  ];
}

my $file = SpillResult::write_table('semantics', $node,
	[ 'property', 'holds' ], \@rows);
is($_->[1], 'T', $_->[0]) foreach @rows;
note("results in $file");

$node->stop;
done_testing();
