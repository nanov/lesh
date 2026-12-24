#!/usr/bin/perl
# spec/bin/stdout_stderr.py without Python 2: [STDOUT [STDERR [STATUS]]].
print $ARGV[0] // 'STDOUT', "\n";
print STDERR $ARGV[1] // 'STDERR', "\n";
exit($ARGV[2] // 0);
