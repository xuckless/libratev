#!/bin/sh
# A mutant's change: replaces OLD (\n is a newline) by NEW in the one FILE it is in. Fails, changing
# nothing, unless it is found exactly once in all of them.
# Usage: proof/edit.sh OLD NEW FILE...
OLD=$1 NEW=$2; export OLD NEW; shift 2
exec perl -0777 -e '
    ($o, $n) = map { s/\\n/\n/gr } @ENV{qw(OLD NEW)};
    for $f (@ARGV) { open F, "<", $f or die; $t{$f} = <F>; $c += () = $t{$f} =~ /\Q$o\E/g; $in = $f if $t{$f} =~ /\Q$o\E/ }
    die "pattern found $c times\n" if $c != 1;
    $t{$in} =~ s/\Q$o\E/$n/; open F, ">", $in or die; print F $t{$in}' "$@"
