# Copyright (c) 2026, PostgreSQL Global Development Group

# test_spill 테스트의 결과 파일을 쓴다: 열을 맞춘 텍스트로, tmp_check 또는
# SPILL_RESULT_DIR 아래에, SPILL_LABEL을 붙인 이름으로.
package SpillResult;

use strict;
use warnings FATAL => 'all';
use POSIX qw(strftime);
use PostgreSQL::Test::Utils;

sub write_table
{
	my ($kind, $node, $header, $rows, $extra) = @_;
	my $label = $ENV{SPILL_LABEL} // 'run';
	my $dir = $ENV{SPILL_RESULT_DIR} // $PostgreSQL::Test::Utils::tmp_check;
	my $file = "$dir/$kind-$label.txt";
	my @w = map { length } @$header;

	foreach my $r (@$rows)
	{
		for my $i (0 .. $#$r - 1)
		{
			$w[$i] = length $r->[$i] if length $r->[$i] > $w[$i];
		}
	}
	# 숫자(또는 '-') 열은 헤더를 포함해 오른쪽 정렬한다
	my @num;
	for my $i (0 .. $#$header - 1)
	{
		$num[$i] = @$rows && !grep { $_->[$i] !~ /^(-?[0-9.]+|-)$/ } @$rows;
	}
	my $line = sub {
		my @c = @_;
		my $s = '';
		for my $i (0 .. $#c)
		{
			# 마지막 열은 자유 텍스트이다
			if    ($i == $#c) { $s .= $c[$i]; }
			elsif ($num[$i])  { $s .= sprintf "%*s  ", $w[$i], $c[$i]; }
			else              { $s .= sprintf "%-*s  ", $w[$i], $c[$i]; }
		}
		$s =~ s/\s+$//;
		return "$s\n";
	};

	open my $fh, '>', $file or die "could not write $file: $!";
	print $fh "# test_spill $kind\n";
	printf $fh "# %-8s %s\n", 'label', $label;
	printf $fh "# %-8s %s\n", 'version',
	  $node->safe_psql('postgres', 'SELECT version()');
	printf $fh "# %-8s %s\n", 'when',
	  strftime('%Y-%m-%d %H:%M:%S', localtime);
	printf $fh "# %-8s %s\n", $_->[0], $_->[1] foreach @{ $extra // [] };
	print $fh "\n";
	print $fh $line->(@$header);
	print $fh $line->(@$_) foreach @$rows;
	close $fh;
	return $file;
}

1;
