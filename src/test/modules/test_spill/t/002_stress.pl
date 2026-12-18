# Copyright (c) 2026, PostgreSQL Global Development Group

# 모델과 대조해 검사하는 무작위 BufFile 연산을 임시 파일과 fileset 파일에
# 대해, 파일 시작 근처와 첫 1GB 세그먼트의 끝 주변에서 수행한다(시드마다
# 약 1GB를 쓴다); 그리고 메모리에 머무는 저장소와 스필하는 저장소에 대한 무작위
# tuplestore 호출을 서로 대조해 검사하며, 몇 바이트짜리 행으로도 검사하는데,
# 이때는 스필한 저장소의 크기에 비해 행이 많다.  요약은 stress-<label>.txt로
# 간다.
#
# SPILL_STRESS_SEEDS(기본값 200)와 SPILL_STRESS_BOUNDARY_SEEDS(기본값 4)가
# 시드 수를, SPILL_STRESS_OPS(기본값 20000)가 시드당 연산 수를 정한다.
use strict;
use warnings FATAL => 'all';
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use SpillResult;
use Test::More;

if (!$ENV{PG_TEST_EXTRA} || $ENV{PG_TEST_EXTRA} !~ /\bspill_stress\b/)
{
	plan skip_all => "test spill_stress not enabled in PG_TEST_EXTRA";
}

my $seeds = $ENV{SPILL_STRESS_SEEDS} // 200;
my $bseeds = $ENV{SPILL_STRESS_BOUNDARY_SEEDS} // 4;
my $nops = $ENV{SPILL_STRESS_OPS} // 20000;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION test_spill');

my @rows;

# 시드마다 호출 하나를 실행하고, 실패 횟수와 첫 번째 실패를 기록한다
sub run_seeds
{
	my ($what, $n, $call, $ops) = @_;
	my ($fail, $first) = (0, '');

	for my $seed (1 .. $n)
	{
		my $sql = "SELECT " . $call->($seed);
		my ($ret, $out, $err) = $node->psql('postgres', $sql);
		next if $ret == 0 && $out =~ /^ok/;
		$fail++;
		if (!$first)
		{
			($first = "$sql: $err") =~ s/\s+/ /g;
		}
	}
	push @rows, [ $what, $n, $ops // $nops, $fail, $first ];
	is($fail, 0, "$what, $n seeds") or diag($first);
}

foreach my $kind (0, 1)
{
	foreach my $boundary (0, 1)
	{
		run_seeds(
			'buffile '
			  . ($kind     ? 'fileset'            : 'temporary')
			  . ($boundary ? ', segment boundary' : ', file start'),
			$boundary ? $bseeds : $seeds,
			sub {
				"test_spill_buffile_stress($_[0], $nops, $kind, "
				  . ($boundary ? 'true' : 'false') . ")";
			});
	}
}
run_seeds('tuplestore, memory against spilled',
	$seeds, sub { "test_spill_tuplestore_stress($_[0], $nops, 70000)" });

# 좁은 행은 긴 저장소를 만들려면 더 많은 연산이 필요하다: 시드는 더
# 적게, 각각은 더 길게
my $narrow_ops = 8 * $nops;
run_seeds(
	'tuplestore, narrow rows',
	int(($seeds + 7) / 8),
	sub { "test_spill_tuplestore_stress($_[0], $narrow_ops, 0)" },
	$narrow_ops);

my $file = SpillResult::write_table('stress', $node,
	[ 'test', 'seeds', 'ops', 'failures', 'first failure' ], \@rows);
note("results in $file");

$node->stop;
done_testing();
