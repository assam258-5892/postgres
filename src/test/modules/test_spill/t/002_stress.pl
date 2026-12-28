# Copyright (c) 2026, PostgreSQL Global Development Group

# 모델과 대조해 검사하는 무작위 BufFile 연산을 임시 파일과 fileset 파일에
# 대해, 파일 시작 근처와 첫 1GB 세그먼트의 끝 주변에서 수행한다(시드마다
# 약 1GB를 쓴다); 그리고 메모리에 머무는 저장소와 스필하는 저장소에 대한 무작위
# tuplestore 호출을 서로 대조해 검사하며, 몇 바이트짜리 행으로도 검사하는데,
# 이때는 스필한 저장소의 크기에 비해 행이 많다.  둘 다
# temp_file_extra_buffers를 여러 값으로 바꿔 실행한다.  요약은
# stress-<label>.txt로 간다.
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

# 시드 $from(기본값 1)부터 $n개 시드마다, 시드의 함수일 수 있는 $setup
# 다음에 $call을 실행한다.  실패 횟수, 첫 번째 실패, $ops(기본값 $nops)로
# 된 행을 추가한다.  $ops는 보고에만 쓰인다.
sub run_seeds
{
	my ($what, $n, $call, $setup, $from, $ops) = @_;
	my ($fail, $first) = (0, '');

	$from //= 1;
	for my $seed ($from .. $from + $n - 1)
	{
		my $sql =
			(ref $setup ? $setup->($seed) : $setup // '')
		  . "SELECT "
		  . $call->($seed);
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

# 파일 시작 근처에서 시도할 여분 버퍼 수
my @nbufs = (1, 3, 16);

# 세그먼트의 끝 주변: 시드 넷마다 1과 16을 각각 스톤이 있을 때와 없을 때
# 실행하고, 그다음 넷은 홀수 시드와 짝수 시드를 바꾼다
my $boundary_setup = sub {
	"SET temp_file_extra_buffers = "
	  . (16, 16, 1, 1, 1, 1, 16, 16)[ ($_[0] - 1) % 8 ] . ";\n";
};

foreach my $kind (0, 1)
{
	foreach my $boundary (0, 1)
	{
		foreach my $i ($boundary ? (undef) : (0 .. $#nbufs))
		{
			my $nb = defined $i ? $nbufs[$i] : undef;
			# 버퍼 수들에 나누어 배분한 시드 수, 올림
			my $n = $boundary ? $bseeds : int(($seeds + $#nbufs) / @nbufs);

			run_seeds(
				'buffile '
				  . ($kind       ? 'fileset'             : 'temporary')
				  . ($boundary   ? ', segment boundary'  : ', file start')
				  . (defined $nb ? ", $nb extra buffers" : ''),
				$n,
				sub {
					"test_spill_buffile_stress($_[0], $nops, $kind, "
					  . ($boundary ? 'true' : 'false') . ")";
				},
				defined $nb
				? "SET temp_file_extra_buffers = $nb;\n"
				: $boundary_setup,
				defined $i ? 1 + $i * $n : 1);
		}
	}
}
# 네 번째 시드마다, 기본값보다 많은 여분 버퍼
my $store_setup =
  sub { $_[0] % 4 ? '' : "SET temp_file_extra_buffers = 256;\n" };

run_seeds('tuplestore, memory against spilled',
	$seeds, sub { "test_spill_tuplestore_stress($_[0], $nops, 70000)" },
	$store_setup);

# 좁은 행은 긴 저장소를 만들려면 더 많은 연산이 필요하다: 시드는 더
# 적게, 각각은 더 길게
my $narrow_ops = 8 * $nops;
run_seeds(
	'tuplestore, narrow rows',
	int(($seeds + 7) / 8),
	sub { "test_spill_tuplestore_stress($_[0], $narrow_ops, 0)" },
	$store_setup, 1, $narrow_ops);

my $file = SpillResult::write_table('stress', $node,
	[ 'test', 'seeds', 'ops', 'failures', 'first failure' ], \@rows);
note("results in $file");

$node->stop;
done_testing();
