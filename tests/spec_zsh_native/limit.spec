# `limit`, `unlimit`, `ttyctl`, `chdir`, `bye` and `logout` (#347), in the lesh
# preset against `zsh -f`.

--- times
limit cputime 1h; limit cputime; limit cputime 2:30; limit cputime; limit cputime 5m; limit cputime
limit cputime 77; limit cputime; ulimit -t; limit cputime 10x 2>/dev/null; print $?

--- sizes
limit filesize 10; limit filesize; limit filesize 10m; limit filesize; limit filesize 3k; limit filesize
limit filesize 2g; limit filesize; limit filesize 1.5m 2>/dev/null; print $?; limit coredumpsize 0; limit coredumpsize

--- counts and starts of names
limit descriptors 200; limit desc; limit desc 201; limit descriptors; limit d 5 2>/dev/null; print $?
limit nosuch 2>/dev/null; print $?; limit descriptors x 2>/dev/null; print $?; limit descriptors 100 maxproc 50; print $?; limit maxproc

--- unlimit
limit coredumpsize 0 filesize 5m; unlimit coredumpsize; limit coredumpsize; unlimit; limit filesize; unlimit nosuch 2>/dev/null; print $?

--- a child has them and a subshell keeps its own
limit descriptors 150; (limit descriptors 99; /bin/sh -c "ulimit -n"); /bin/sh -c "ulimit -n"

--- the messages
{ limit nosuch; limit d; limit descriptors x; limit cputime 5x; limit -x; unlimit -x; } 2>&1 | sed "s/^[^:]*://"

--- ttyctl
ttyctl; ttyctl -f; ttyctl; ttyctl -u; ttyctl; ttyctl -x 2>/dev/null; print $?; ttyctl a 2>/dev/null; print $?

--- chdir
chdir /usr; print $PWD; chdir /nosuch 2>&1 | sed "s/^[^:]*://"; chdir -; print $?

--- bye
trap "print t" EXIT; f() { bye 3 }; f; print no

--- logout outside a login shell
(logout; print no) 2>/dev/null; print $?
