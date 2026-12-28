#!/usr/bin/env python3
"""Random integer programs, `zsh -f` beside lesh: the base a number is shown in (#319).

    python3 tools/bases_diff.py [LESH] [N] [SEED]

Prints the first five programs that differ and how many are the same; exit 1 when
any differs. No program reads a variable beside a `++` of it: zsh reads it late,
so that `b - b++` is -1 there. Two differences are left on purpose: an integer
shown without its prefix (`[##8]`) and then made a float is read again as decimal in
zsh, 64 as 100, and `typeset -i` on text that is no number ends zsh's evaluation.
"""
import os,random,subprocess,sys,tempfile
import memory_guard
memory_guard.start()
L=os.path.abspath(sys.argv[1] if len(sys.argv)>1 else "build/release/lesh"); N=int(sys.argv[2]) if len(sys.argv)>2 else 1500; random.seed(int(sys.argv[3]) if len(sys.argv)>3 else 1)
V="abc"
def const(): return random.choice(["0xff","0x1F","0b101","16#1f","2#101","8#17","[16]31","7","255","010","0","36#z","[#16] 255","[##8] 64","10#12"])
def expr(d=0):
    r=random.random()
    if d>2 or r<.4: return const() if random.random()<.6 else random.choice(V)
    if r<.75: return f"{expr(d+1)} {random.choice(['+','-','*','|','&','^','<<'][:6])} {expr(d+1)}"
    if r<.85: return f"({expr(d+1)})"
    return f"{expr(d+1)} ? {expr(d+1)} : {expr(d+1)}"
def stmt():
    v=random.choice(V); r=random.random()
    if r<.03: return f"(( {v}++ ))"
    if r<.3: return f"(( {v} {random.choice(['=','+=','|=','='])} {expr()} ))"
    if r<.42: return f"integer {v}={random.choice(['0xff','5','16#1f','010','a','7+0x10'])}"
    if r<.5: return f"typeset -i {random.choice([2,8,10,16,36])} {v}"
    if r<.58: return f"typeset -i {v}"
    if r<.7: return f"{v}={random.choice(['12','0x20','16#A','-3','010'])}"
    if r<.76: return f"unset {v}"
    if r<.82: return f"let '{v}={const()}'"
    if r<.87: return f"{v}+={random.choice(['1','0x3'])}"
    if r<.9: return f"typeset -F 2 {v}"
    if r<.93: return random.choice(["setopt cbases","unsetopt cbases","setopt octalzeroes","unsetopt octalzeroes"])
    if r<.96: return f"for (( {v}=0x1; {v}<3; {v}++ )); do print -r -- $%s; done"%v
    return f"f() {{ local -i {v}=0x7; print -r -- ${v}; (( {v} += 1 )); print -r -- ${v} }}; f"
home=tempfile.mkdtemp(prefix="ba."); env={"PATH":"/usr/bin:/bin","HOME":home}
def run(argv,s):
    try: p=subprocess.run(argv+["-c",s],env=env,cwd=home,stdin=subprocess.DEVNULL,capture_output=True,timeout=5,start_new_session=True)
    except subprocess.TimeoutExpired: return "TIMEOUT"
    return p.stdout.decode(errors="replace")[:4000], bool(p.stderr)
bad=0
for k in range(N):
    s="\n".join([stmt()+'; print -r -- "$a $b $c"' for _ in range(random.randint(2,6))]+["typeset -p a b c 2>/dev/null","print -r -- ${(t)a} ${(t)b} $(( a )) $(( b + 0 ))"])
    z=run(["/bin/zsh","-f"],s); l=run([L],s)
    if z!=l:
        bad+=1
        if bad<=5:
            zl,ll=z[0].splitlines(),l[0].splitlines(); i=next((i for i,(x,y) in enumerate(zip(zl,ll)) if x!=y),min(len(zl),len(ll)))
            print(f"--- {k}\n{s}\n  first at line {i}: zsh {zl[i:i+1]} lesh {ll[i:i+1]} stderr {z[1]}/{l[1]}")
print(f"{N-bad} of {N} same")
sys.exit(bad != 0)
