#!/usr/bin/perl
# spec/bin/read_from_fd.py without Python 2: one read of up to 1024 bytes from
# each descriptor named, `N: ` before it.
use POSIX ();
$| = 1;
for my $fd (@ARGV) {
	my $n = POSIX::read($fd, my $buf, 1024);
	if (!defined $n) {
		print STDERR "FATAL: Error reading from fd $fd: $!\n";
		exit 1;
	}
	print "$fd: ", $n > 0 ? $buf : '';
}
