#!/usr/bin/perl
# spec/bin/printenv.py without Python 2: one line per name, None when unset.
print defined $ENV{$_} ? $ENV{$_} : 'None', "\n" for @ARGV;
