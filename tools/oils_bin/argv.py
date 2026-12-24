#!/usr/bin/perl
# Prints its arguments as Python 2's repr() of a list of byte strings does: the
# output the Oils spec tests record (third_party/oils-tests/spec/bin/argv.py).
# In perl because Python 2 is gone and most cases start this several times.
sub py2_repr {
	my ($s) = @_;
	my $q = ($s =~ /'/ && $s !~ /"/) ? '"' : "'";
	$s =~ s/\\/\\\\/g;
	$s =~ s/'/\\'/g if $q eq "'";
	$s =~ s/\t/\\t/g;
	$s =~ s/\n/\\n/g;
	$s =~ s/\r/\\r/g;
	$s =~ s/([^\x20-\x7e])/sprintf('\\x%02x', ord($1))/ge;
	return "$q$s$q";
}
print '[', join(', ', map { py2_repr($_) } @ARGV), "]\n";
