#!/usr/bin/env perl
#
# Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not
# use this file except in compliance with the License. You may obtain a copy of
# the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
# WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the
# License for the specific language governing permissions and limitations under
# the License.
#
# Lint a ported TAP test (yb.port.NAME.pl) against upstream's NAME.pl.
#
# Usage: yb_ported_tap_test.pl PORTED ORIGINAL
#
# 1. Every hunk that differs from upstream must contain a line with "yb" (case
#    insensitive).  Unlike the per-line rule for .sql and .spec ports, one
#    marker per hunk is enough, and a hunk that only adds braces and blank lines
#    needs none: wrapping upstream lines in a SKIP or TODO block adds a closing
#    brace that cannot carry one.  A hunk that only removes upstream lines has
#    no line to carry one: leave a "# YB: ..." comment in their place, which
#    makes it a change hunk.
# 2. A line whose only change is whitespace must not start inside a string
#    literal in upstream: re-indenting the continuation lines of a multi-line
#    string changes the string, and with it what a test expects.

use strict;
use warnings;

my ($ported, $orig) = @ARGV;
die "usage: $0 PORTED ORIGINAL\n" unless defined $orig;

sub slurp
{
    my ($path) = @_;
    open(my $fh, '<', $path) or die "$path: $!\n";
    my @lines = <$fh>;
    close $fh;
    chomp @lines;
    return @lines;
}

my @p = slurp($ported);
my @o = slurp($orig);

# arc lint parses the message as [^:]+, and drops a line whose message has a
# colon in it.
sub report
{
    my ($severity, $name, $msg, $lineno) = @_;
    my $text = $lineno >= 1 && $lineno <= @p ? $p[ $lineno - 1 ] : '';
    print "$severity:$name:$msg:$lineno:$text\n";
    return;
}

# Hunks of "diff PORTED ORIGINAL", in normal format, as [ported first line,
# ported last line (first - 1 when the hunk has none), original first, last].
sub hunks
{
    my @flags = @_;
    my @h;
    open(my $diff, '-|', 'diff', @flags, $ported, $orig) or die "diff: $!\n";
    while (<$diff>)
    {
        next unless /^(\d+)(?:,(\d+))?([acd])(\d+)(?:,(\d+))?$/;
        my ($p1, $p2, $op, $o1, $o2) = ($1, $2 // $1, $3, $4, $5 // $4);
        # In normal format, the side with no lines names the line before.
        ($p1, $p2) = ($p1 + 1, $p1) if $op eq 'a';
        ($o1, $o2) = ($o1 + 1, $o1) if $op eq 'd';
        push @h, [ $p1, $p2, $o1, $o2 ];
    }
    close $diff;
    return @h;
}

my @exact = hunks();

for my $h (@exact)
{
    my ($p1, $p2, $o1, $o2) = @$h;
    next if grep { $p[ $_ - 1 ] =~ /yb/i } $p1 .. $p2;
    next if $o1 > $o2 && !grep { $p[ $_ - 1 ] !~ /^\s*[{}]?\s*$/ } $p1 .. $p2;
    my $at = $p1 <= $p2 ? $p1 : ($p1 > 1 ? $p1 - 1 : 1);
    report('warning', 'missing_yb_marker_in_ported_test',
        "This hunk differs from $orig and has no line with \"yb\" in it", $at);
}

# Which upstream lines start inside a string literal.  A scanner good enough
# for test files: quotes, q() and qq() with bracketing or other delimiters,
# here-documents and comments.
my @in_string = (0) x (@o + 1);
{
    my ($close, $open, $depth, $heredoc) = (undef, undef, 0, undef);
    my %pair = ('(' => ')', '{' => '}', '[' => ']', '<' => '>');
    for my $i (0 .. $#o)
    {
        my $line = $o[$i];
        $in_string[ $i + 1 ] = (defined $close || defined $heredoc) ? 1 : 0;
        if (defined $heredoc)
        {
            $heredoc = undef if $line =~ /^\s*\Q$heredoc\E$/;
            next;
        }
        my @c = split //, $line;
        for (my $k = 0; $k < @c; $k++)
        {
            my $ch = $c[$k];
            if (defined $close)
            {
                if ($ch eq '\\') { $k++; next; }
                if (defined $open && $ch eq $open) { $depth++; next; }
                if ($ch eq $close)
                {
                    if ($depth > 0) { $depth--; next; }
                    ($close, $open) = (undef, undef);
                }
                next;
            }
            last if $ch eq '#';
            my $rest = substr($line, $k);
            if ($rest =~ /^<<~?(["']?)([A-Za-z_]\w*)\1/)
            {
                $heredoc = $2;
                last;
            }
            if ($rest =~ /^((?:qq|qr|qw|q|m)\s*)([^\w\s])/
                && ($k == 0 || $c[ $k - 1 ] !~ /[\w\$\@%]/))
            {
                my ($prefix, $d) = ($1, $2);
                $k += length($prefix);
                ($open, $close, $depth) =
                  exists $pair{$d} ? ($d, $pair{$d}, 0) : (undef, $d, 0);
                next;
            }
            if ($ch eq '"' || $ch eq "'")
            {
                ($open, $close, $depth) = (undef, $ch, 0);
            }
        }
    }
}

# Pair the lines that "diff -w" finds equal but "diff" does not: those
# changed only in whitespace.
my @ws = hunks('-w');
my ($pi, $oi) = (1, 1);
for my $h (@ws, [ scalar(@p) + 1, scalar(@p), scalar(@o) + 1, scalar(@o) ])
{
    my ($p1, $p2, $o1, $o2) = @$h;
    while ($pi < $p1 && $oi < $o1)
    {
        if ($p[ $pi - 1 ] ne $o[ $oi - 1 ] && $in_string[$oi])
        {
            report('error', 'whitespace_changed_in_string',
                "Only whitespace differs from line $oi of $orig, which is inside "
                  . 'a string literal there, so this changes the string', $pi);
        }
        $pi++;
        $oi++;
    }
    ($pi, $oi) = ($p2 + 1, $o2 + 1);
}
