# Copyright (c) 2026, PostgreSQL Global Development Group

# 윈도우 절, 커서 및 다른 tuplestore 사용자는 무작위 윈도우 쿼리와 고정
# 시나리오에서, tuplestore가 스필하든(work_mem 64kB) 하지 않든(1GB) 같은 결과를
# 낸다.  요약은 window-<label>.txt로 간다.
#
# SPILL_WINDOW_QUERIES(기본값 300)는 무작위 쿼리 수를, SPILL_WINDOW_SEED
# (기본값 1)는 그 시드를 정한다.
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

my $nqueries = $ENV{SPILL_WINDOW_QUERIES} // 300;
srand($ENV{SPILL_WINDOW_SEED} // 1);

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(extra => ['--no-locale']);
$node->start;

# o는 RANGE와 GROUPS를 위한 동률 값을 가진다.  pad는 저장되지 않고 wv에서
# 계산되므로 압축되지 않은 채 tuplestore에 도달한다; 50행마다 한 행은 블록보다
# 넓다.
$node->safe_psql(
	'postgres', q{
CREATE TABLE w AS
  SELECT i, i % 3 AS g, i / 7 AS o, (i * 37) % 101 AS v
  FROM generate_series(1, 3000) i;
CREATE VIEW wv AS
  SELECT i, g, o, v,
         repeat(md5(i::text), CASE WHEN i % 50 = 0 THEN 300 ELSE 1 + i % 7 END) AS pad
  FROM w OFFSET 0;
CREATE TABLE small AS SELECT i FROM generate_series(1, 100) i;
VACUUM ANALYZE w, small;
});

# 스크립트를 두 설정으로 실행한다; 두 출력과, 둘 중 하나에 오류가 있는지
# 여부를 반환한다
sub both
{
	my ($sql) = @_;
	my @out;
	my $err = 0;
	foreach my $wm ('64kB', '1GB')
	{
		my ($stdout, $stderr);
		my $ret = $node->psql(
			'postgres', "SET work_mem = '$wm';\n$sql",
			stdout => \$stdout,
			stderr => \$stderr);
		$err = 1 if $ret != 0 || $stderr =~ /ERROR|FATAL|PANIC/;
		push @out, "$stdout\n$stderr";
	}
	return (@out, $err);
}

sub pick { return $_[ int(rand(@_)) ]; }

my @offsets = (0, 1, 5, 50, 300, 1500);

# 프레임 경계와 그 순위: start는 end보다 뒤에 와서는 안 된다
sub bound
{
	my ($is_start) = @_;
	my @b =
	  $is_start
	  ? (
		[ 'UNBOUNDED PRECEDING', 0 ],
		[ 'P', 1 ],
		[ 'CURRENT ROW', 2 ],
		[ 'F', 3 ])
	  : (
		[ 'P', 1 ],
		[ 'CURRENT ROW', 2 ],
		[ 'F', 3 ],
		[ 'UNBOUNDED FOLLOWING', 4 ]);
	my ($s, $r) = @{ pick(@b) };
	$s = pick(@offsets) . ' PRECEDING' if $s eq 'P';
	$s = pick(@offsets) . ' FOLLOWING' if $s eq 'F';
	return ($s, $r);
}

sub window_query
{
	my $part = rand() < 0.5 ? 'PARTITION BY g ' : '';
	my $expr;

	if (rand() < 0.25)
	{
		# 프레임을 무시하고 전체 순서가 필요한 함수
		my $k = pick(1, 2, 10, 300, 2000);
		$expr = pick(
			"lead(v, $k)", "lag(v, $k)",
			'row_number()', 'rank()',
			'ntile(5)', "lead(length(pad), $k)"
		) . " OVER (${part}ORDER BY o, i)";
	}
	else
	{
		my $mode = pick('ROWS', 'RANGE', 'GROUPS');
		my ($start, $sr, $end, $er);
		do
		{
			($start, $sr) = bound(1);
			($end, $er) = bound(0);
		} while ($sr > $er);
		my $excl = pick(
			'',
			'',
			' EXCLUDE CURRENT ROW',
			' EXCLUDE GROUP',
			' EXCLUDE TIES',
			' EXCLUDE NO OTHERS');

		# 동료 행(peer)은 어떤 순서로든 올 수 있으므로, 고유 키로 정렬하는 ROWS
		# 프레임만 순서에 의존하는 함수를 사용할 수 있다
		my ($order, $fn);
		if ($mode eq 'ROWS')
		{
			$order = 'o, i';
			$fn = pick(
				'sum(v)', 'count(*)',
				'min(v)', 'max(v)',
				'avg(v)', 'first_value(v)',
				'last_value(v)', 'nth_value(v, 3)',
				'max(length(pad))');
		}
		else
		{
			$order = 'o';
			$fn = pick(
				'sum(v)', 'count(*)', 'min(v)', 'max(v)',
				'avg(v)', 'max(length(pad))');
		}
		$expr =
		  "$fn OVER (${part}ORDER BY $order $mode BETWEEN $start AND $end$excl)";
	}
	return "SELECT md5(string_agg(i || ':' || coalesce(f::text, '-') || ':' "
	  . "|| length(pad), ',' ORDER BY i)) FROM (SELECT i, pad, $expr AS f FROM wv) s;";
}

my @rows;
my ($fail, $first) = (0, '');
for my $q (1 .. $nqueries)
{
	my $sql = window_query();
	my ($spill, $mem, $err) = both($sql);
	next if $spill eq $mem && !$err;
	$fail++;
	$first ||= "query $q: $sql";
}
push @rows, [ 'random window queries', $nqueries, $fail, $first ];
is($fail, 0, "$nqueries random window queries") or diag($first);

my %scenarios = (
	'scroll cursor past either end' => q{
BEGIN;
DECLARE a1 SCROLL CURSOR FOR SELECT i, repeat('x', 100) AS p FROM generate_series(1, 20000) i;
FETCH LAST FROM a1;
FETCH BACKWARD 2 FROM a1;
FETCH ABSOLUTE 1 FROM a1;
FETCH BACKWARD 1 FROM a1;
FETCH BACKWARD 1 FROM a1;
FETCH FORWARD 1 FROM a1;
MOVE FORWARD ALL IN a1;
FETCH FORWARD 1 FROM a1;
FETCH BACKWARD 1 FROM a1;
MOVE BACKWARD ALL IN a1;
FETCH BACKWARD 1 FROM a1;
FETCH FORWARD 1 FROM a1;
COMMIT;
},
	'held cursors, scroll and no scroll' => q{
BEGIN;
DECLARE b1 SCROLL CURSOR WITH HOLD FOR SELECT i, repeat('x', 100) AS p FROM generate_series(1, 20000) i;
MOVE FORWARD ALL IN b1;
COMMIT;
FETCH BACKWARD 1 FROM b1;
FETCH ABSOLUTE 5 FROM b1;
CLOSE b1;
BEGIN;
DECLARE c1 NO SCROLL CURSOR WITH HOLD FOR SELECT i, repeat('x', 100) AS p FROM generate_series(1, 20000) i;
MOVE FORWARD 15000 IN c1;
COMMIT;
FETCH 1 FROM c1;
CLOSE c1;
},
	'held cursor moves' => q{
BEGIN; DECLARE c SCROLL CURSOR WITH HOLD FOR SELECT i, repeat('x', 1000) FROM small ORDER BY i; COMMIT;
FETCH PRIOR FROM c; MOVE BACKWARD 5 IN c; FETCH 1 FROM c;
MOVE FORWARD 10 IN c; FETCH 1 FROM c; MOVE BACKWARD 3 IN c; FETCH 1 FROM c;
MOVE BACKWARD ALL IN c; FETCH 1 FROM c; MOVE BACKWARD 1 IN c; MOVE BACKWARD 1 IN c; FETCH 1 FROM c;
MOVE FORWARD ALL IN c; FETCH 1 FROM c; FETCH PRIOR FROM c; MOVE FORWARD ALL IN c; MOVE BACKWARD 1 IN c; FETCH 1 FROM c;
MOVE ABSOLUTE 99 IN c; FETCH 1 FROM c; MOVE ABSOLUTE 105 IN c; FETCH PRIOR FROM c;
MOVE ABSOLUTE 0 IN c; FETCH 1 FROM c; MOVE ABSOLUTE -1 IN c; FETCH PRIOR FROM c;
MOVE ABSOLUTE 50 IN c; MOVE RELATIVE -25 IN c; FETCH 1 FROM c; MOVE RELATIVE 200 IN c; FETCH PRIOR FROM c;
MOVE RELATIVE -200 IN c; FETCH 1 FROM c; MOVE FORWARD 100 IN c; MOVE FORWARD 1 IN c; FETCH BACKWARD 1 FROM c;
CLOSE c;
},
	'CTE read twice in lockstep' => q{
SET enable_hashjoin = off;
SET enable_nestloop = off;
WITH c AS MATERIALIZED (SELECT i, repeat('x', 100) AS p FROM generate_series(1, 20000) i ORDER BY i)
SELECT count(*), sum(c1.i), sum(length(c2.p)) FROM c c1 JOIN c c2 USING (i);
WITH c AS MATERIALIZED (SELECT i, repeat('x', 100) AS p FROM generate_series(1, 5000) i)
SELECT c1.i, (SELECT count(*) FROM c c2 WHERE c2.i <= c1.i) AS n, (SELECT sum(length(p)) FROM c c3) AS s
FROM c c1 WHERE c1.i BETWEEN 1001 AND 1003;
},
	'frames over many wide rows' => q{
CREATE TEMP TABLE tsidx_rows AS
  SELECT i, (i * 7919) % 10007 AS w, md5(i::text) || repeat('z', (i % 7) * 20) AS v
  FROM generate_series(1, 8000) i;
SELECT md5(string_agg(concat_ws(',', i, m1, m2, m3, s1, f1, n1, l1, g1, g2, c1, x1), ';' ORDER BY i))
FROM (SELECT i,
  max(w) OVER (ORDER BY i ROWS BETWEEN 500 PRECEDING AND CURRENT ROW) AS m1,
  max(w) OVER (ORDER BY i ROWS BETWEEN 300 PRECEDING AND 300 FOLLOWING) AS m2,
  max(w) OVER (ORDER BY i ROWS BETWEEN CURRENT ROW AND 300 FOLLOWING) AS m3,
  sum(i) OVER (ORDER BY i ROWS BETWEEN 2000 PRECEDING AND CURRENT ROW) AS s1,
  first_value(v) OVER (ORDER BY i ROWS BETWEEN 1000 PRECEDING AND CURRENT ROW) AS f1,
  nth_value(v, 1000) OVER (ORDER BY i ROWS BETWEEN UNBOUNDED PRECEDING
                                              AND UNBOUNDED FOLLOWING) AS n1,
  last_value(v) OVER (ORDER BY i ROWS BETWEEN CURRENT ROW AND 1000 FOLLOWING) AS l1,
  lag(v, 700) OVER (ORDER BY i) AS g1,
  lead(v, 700) OVER (ORDER BY i) AS g2,
  count(*) OVER (ORDER BY i / 10 RANGE BETWEEN 50 PRECEDING AND 50 FOLLOWING) AS c1,
  max(w) OVER (ORDER BY i / 5 GROUPS BETWEEN 100 PRECEDING AND 100 FOLLOWING
               EXCLUDE CURRENT ROW) AS x1
FROM tsidx_rows) f;
},
	'held cursor moved before commit' => q{
BEGIN;
DECLARE tsidx_cur SCROLL CURSOR WITH HOLD FOR
  SELECT i FROM generate_series(1, 20000) i;
MOVE ABSOLUTE 15000 IN tsidx_cur;
COMMIT;
FETCH RELATIVE 0 FROM tsidx_cur;
FETCH ABSOLUTE 7 FROM tsidx_cur;
FETCH BACKWARD 1 FROM tsidx_cur;
FETCH ABSOLUTE 19999 FROM tsidx_cur;
CLOSE tsidx_cur;
},
	'window over many rows of 1.9kB' => q{
CREATE TEMP TABLE tsidx_wide AS
  SELECT i, repeat('x', 1900) AS p FROM generate_series(1, 20000) i;
SELECT count(*), sum(s) FROM
  (SELECT i, p, sum(i) OVER (ORDER BY i ROWS BETWEEN 100 PRECEDING AND CURRENT ROW) s
   FROM tsidx_wide) w
WHERE length(p) = 1900;
},
	'many read pointers into one store' => q{
CREATE TEMP TABLE tsidx_many AS
  SELECT i, md5(i::text) || repeat('y', i % 50) AS v FROM generate_series(1, 8000) i;
SELECT md5(string_agg(concat_ws(',', i, a1, b1, a2, b2, a3, b3, a4, b4, a5, b5,
                                a6, b6, a7, b7, a8, b8, s1, f1), ';' ORDER BY i))
FROM (SELECT i,
  lag(v, 100) OVER w AS a1, lead(v, 100) OVER w AS b1,
  lag(v, 300) OVER w AS a2, lead(v, 300) OVER w AS b2,
  lag(v, 600) OVER w AS a3, lead(v, 600) OVER w AS b3,
  lag(v, 1000) OVER w AS a4, lead(v, 1000) OVER w AS b4,
  lag(v, 1500) OVER w AS a5, lead(v, 1500) OVER w AS b5,
  lag(v, 2100) OVER w AS a6, lead(v, 2100) OVER w AS b6,
  lag(v, 2800) OVER w AS a7, lead(v, 2800) OVER w AS b7,
  lag(v, 3600) OVER w AS a8, lead(v, 3600) OVER w AS b8,
  sum(i) OVER (ORDER BY i ROWS BETWEEN 1500 PRECEDING AND 700 FOLLOWING) AS s1,
  first_value(v) OVER (ORDER BY i ROWS BETWEEN 2500 PRECEDING AND CURRENT ROW) AS f1
FROM tsidx_many WINDOW w AS (ORDER BY i)) q;
},
	'hash join of rows wider than a block' => q{
SET enable_mergejoin = off;
SET enable_nestloop = off;
SET hash_mem_multiplier = 1;
SELECT count(*), sum(length(a.p) + length(b.p)), sum(a.i * 3 + b.i)
FROM (SELECT i, repeat(md5(i::text), 400) AS p
      FROM generate_series(1, 3000) i OFFSET 0) a
JOIN (SELECT i, repeat(md5((i * 7)::text), 300) AS p
      FROM generate_series(1, 3000) i OFFSET 0) b USING (i);
},
	# work_mem을 스스로 정하고 행도 스스로 확인하므로, 두 실행은 같은 일을
	# 한다
	'scroll cursor at many work_mem sizes' => q{
CREATE FUNCTION pg_temp.wide_first(n int) RETURNS TABLE (g int, p text)
LANGUAGE plpgsql AS $$
BEGIN
  RETURN QUERY SELECT i, CASE WHEN i <= 30 THEN repeat('x', 1500) ELSE '' END
    FROM generate_series(1, n) i;
END $$;
CREATE FUNCTION pg_temp.check_copyout() RETURNS text LANGUAGE plpgsql AS $$
DECLARE
  c refcursor;
  r record;
  k int;
BEGIN
  -- 이 크기들 중 일부는 memtuples를 홀수 길이로 남긴다
  FOR kb IN 77..700 BY 13 LOOP
    PERFORM set_config('work_mem', kb || 'kB', true);
    OPEN c SCROLL FOR SELECT * FROM pg_temp.wide_first(50000);
    FOREACH k IN ARRAY ARRAY[50000, 1, 25000, 49999, 2, 37501] LOOP
      FETCH ABSOLUTE k FROM c INTO r;
      IF r.g IS DISTINCT FROM k THEN
        RAISE EXCEPTION 'work_mem %kB: row % read as %', kb, k, r.g;
      END IF;
    END LOOP;
    CLOSE c;
  END LOOP;
  RETURN 'ok';
END $$;
SELECT pg_temp.check_copyout();
},
	'transition table read several times' => q{
CREATE TEMP TABLE e1 (i int, p text);
INSERT INTO e1 SELECT i, repeat('x', 100) FROM generate_series(1, 20000) i;
CREATE FUNCTION pg_temp.e1_trig() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE r record;
BEGIN
  SELECT count(*) AS n, sum(i) AS s INTO r FROM newt;
  RAISE NOTICE 'q1 % %', r.n, r.s;
  SELECT count(*) AS n FROM newt a JOIN newt b USING (i) INTO r;
  RAISE NOTICE 'q2 %', r.n;
  FOR r IN SELECT i FROM newt WHERE i % 5000 = 0 ORDER BY i LOOP
    RAISE NOTICE 'q3 %', r.i;
  END LOOP;
  RETURN NULL;
END $$;
CREATE TRIGGER e1t AFTER UPDATE ON e1 REFERENCING NEW TABLE AS newt
  FOR EACH STATEMENT EXECUTE FUNCTION pg_temp.e1_trig();
UPDATE e1 SET i = i + 1;
},
	# 결과만 비교한다; 스캔들이 자기 읽기 포인터를 따로 잡지 않는지는 여기서
	# 검사하지 않는다
	'transition table queries that stop or fail part way' => q{
CREATE TEMP TABLE e2 (i int, p text);
INSERT INTO e2 SELECT i, repeat('x', 100) FROM generate_series(1, 20000) i;
CREATE FUNCTION pg_temp.e2_trig() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE s bigint := 0; v int; n int := 0;
BEGIN
  -- 각 쿼리는 스필한 테이블의 서로 다른 블록에서 멈춘다
  FOR k IN 0..19999 BY 97 LOOP
    SELECT i INTO v FROM newt OFFSET k LIMIT 1;
    s := s + v;
  END LOOP;
  IF s <> (SELECT sum(k + 2) FROM generate_series(0, 19999, 97) k) THEN
    RAISE EXCEPTION 'offset sum %', s;
  END IF;
  RAISE NOTICE 'sum %', s;
  -- 각 쿼리는 도중에 실패하고, 그 오류를 잡는다
  FOR k IN 1..20000 BY 97 LOOP
    BEGIN
      PERFORM 1 FROM newt WHERE 1 / (i - 1 - k) IS NULL;
    EXCEPTION WHEN division_by_zero THEN
      n := n + 1;
    END;
  END LOOP;
  RAISE NOTICE 'caught %', n;
  -- 외부 스캔과, 그 행마다 재스캔되는 서브플랜이 번갈아 진행된다; 서브플랜은
  -- 외부 행을 지나서, 그 앞에서, 또는 끝에서 멈춘다
  SELECT sum((SELECT b.i FROM newt b WHERE b.i > a.i LIMIT 1)) INTO s
    FROM newt a WHERE a.i % 1000 = 0;
  IF s <> (SELECT sum(a + 1) FROM generate_series(1000, 20000, 1000) a) THEN
    RAISE EXCEPTION 'next %', s;
  END IF;
  SELECT sum((SELECT b.i FROM newt b WHERE b.i > a.i - 500 LIMIT 1)) INTO s
    FROM newt a WHERE a.i % 1000 = 0;
  IF s <> (SELECT sum(a - 499) FROM generate_series(1000, 20000, 1000) a) THEN
    RAISE EXCEPTION 'behind %', s;
  END IF;
  SELECT sum((SELECT count(*) FROM newt b WHERE b.i > a.i)) INTO s
    FROM newt a WHERE a.i % 1000 = 0;
  IF s <> (SELECT sum(20001 - a) FROM generate_series(1000, 20000, 1000) a) THEN
    RAISE EXCEPTION 'rest %', s;
  END IF;
  RAISE NOTICE 'interleaved ok';
  RETURN NULL;
END $$;
CREATE TRIGGER e2t AFTER UPDATE ON e2 REFERENCING NEW TABLE AS newt
  FOR EACH STATEMENT EXECUTE FUNCTION pg_temp.e2_trig();
UPDATE e2 SET i = i + 1;
},);

foreach my $name (sort keys %scenarios)
{
	my ($spill, $mem, $err) = both($scenarios{$name});
	my $ok = $spill eq $mem && !$err;
	push @rows,
	  [ $name, 1, $ok ? 0 : 1, $ok ? '' : $err ? 'error' : 'output differs' ];
	ok($ok, $name) or diag("64kB:\n$spill\n1GB:\n$mem");
}

my $file = SpillResult::write_table('window', $node,
	[ 'test', 'queries', 'failures', 'first failure' ], \@rows);
note("results in $file");

$node->stop;
done_testing();
