# A group that comes from a value is no pattern in POSIX (#347).

--- case
p='(a|b)'; case a in $p) echo y;; *) echo n;; esac
case '(a|b)' in $p) echo y;; *) echo n;; esac
case '(a|b)' in "$p") echo y;; *) echo n;; esac
case a in $(echo '(a|b)')) echo y;; *) echo n;; esac
p='(a)*'; case '(a)z' in $p) echo y;; *) echo n;; esac
p='[(]a)'; case '(a)' in $p) echo y;; *) echo n;; esac
p='(a'; case '(a' in $p) echo y;; *) echo n;; esac
p='a|b'; case a in $p) echo y;; *) echo n;; esac

--- trims
p='(a|b)'; x='(a|b)c'; echo "${x#$p}" "${x%c}"; x=ac; echo "${x#$p}" "${x##$p}"; x=ca; echo "${x%$p}" "${x%%$p}"

--- globs
touch 'q(a|b)' qa 'q(a)z'; p='q(a|b)'; echo $p; p='q(a|b)*'; echo $p; p='q(a)*'; echo $p
