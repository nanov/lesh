#include "runtime/alias_packs.h"

#include <algorithm>
#include <array>
#include <iterator>

// See alias_packs.h. A line of a pack is `name=text`, the text as it stands after
// `alias name=` once its quotes are gone. AN ALIAS THAT DESTROYS WORK does what its
// users know it to do and never more: `gpf` keeps its --force-with-lease, `dipru`
// and `dvprune` ask.

namespace lesh::runtime::alias_packs {

namespace {

constexpr std::string_view kGit = R"pack(
g=git
ga=git add
gaa=git add --all
gapa=git add --patch
gau=git add --update
gav=git add --verbose
gam=git am
gama=git am --abort
gamc=git am --continue
gams=git am --skip
gamscp=git am --show-current-patch
gap=git apply
gapt=git apply --3way
gbs=git bisect
gbsb=git bisect bad
gbsg=git bisect good
gbsn=git bisect new
gbso=git bisect old
gbsr=git bisect reset
gbss=git bisect start
gbl=git blame -w
gb=git branch
gba=git branch --all
gbd=git branch --delete
gbD=git branch --delete --force
gbm=git branch --move
gbnm=git branch --no-merged
gbr=git branch --remotes
gbg=LC_ALL=C git branch -vv | grep ": gone\]"
gbgd=git for-each-ref --format="%(if:equals=[gone])%(upstream:track)%(then)%(refname:short)%(end)" refs/heads | grep . | xargs git branch --delete
gbgD=git for-each-ref --format="%(if:equals=[gone])%(upstream:track)%(then)%(refname:short)%(end)" refs/heads | grep . | xargs git branch --delete --force
ggsup=git branch --set-upstream-to="origin/$(git_current_branch)"
gco=git checkout
gcor=git checkout --recurse-submodules
gcb=git checkout -b
gcB=git checkout -B
gcd=git checkout "$(git_develop_branch)"
gcm=git checkout "$(git_main_branch)"
gcp=git cherry-pick
gcpa=git cherry-pick --abort
gcpc=git cherry-pick --continue
gclean=git clean --interactive -d
gcl=git clone --recurse-submodules
gclf=git clone --recurse-submodules --shallow-submodules --filter=blob:none --also-filter-submodules
gc=git commit --verbose
gc!=git commit --verbose --amend
gcn=git commit --verbose --no-edit
gcn!=git commit --verbose --no-edit --amend
gca=git commit --verbose --all
gca!=git commit --verbose --all --amend
gcan!=git commit --verbose --all --no-edit --amend
gcans!=git commit --verbose --all --signoff --no-edit --amend
gcann!=git commit --verbose --all --date=now --no-edit --amend
gcam=git commit --all --message
gcas=git commit --all --signoff
gcasm=git commit --all --signoff --message
gcmsg=git commit --message
gcsm=git commit --signoff --message
gcs=git commit --gpg-sign
gcss=git commit --gpg-sign --signoff
gcssm=git commit --gpg-sign --signoff --message
gcfu=git commit --fixup
gcf=git config --list
gdct=git describe --tags "$(git rev-list --tags --max-count=1)"
gd=git diff
gdca=git diff --cached
gdcw=git diff --cached --word-diff
gds=git diff --staged
gdw=git diff --word-diff
gdup=git diff @{upstream}
gdt=git diff-tree --no-commit-id --name-only -r
gf=git fetch
gfa=git fetch --all --tags --prune
gfo=git fetch origin
gg=git gui citool
gga=git gui citool --amend
ghh=git help
glgg=git log --graph
glgga=git log --graph --decorate --all
glgm=git log --graph --max-count=10
glol=git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ar) %C(blue)<%an>%C(reset)"
glols=git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ar) %C(blue)<%an>%C(reset)" --stat
glola=git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ar) %C(blue)<%an>%C(reset)" --all
glod=git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ad) %C(blue)<%an>%C(reset)"
glods=git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ad) %C(blue)<%an>%C(reset)" --date=short
glo=git log --oneline --decorate
glog=git log --oneline --decorate --graph
gloga=git log --oneline --decorate --graph --all
glg=git log --stat
glgp=git log --stat --patch
gwch=git log --patch --abbrev-commit --pretty=medium --raw
gfg=git ls-files | grep
gignored=git ls-files -v | grep "^[[:lower:]]"
gignore=git update-index --assume-unchanged
gunignore=git update-index --no-assume-unchanged
gm=git merge
gma=git merge --abort
gmc=git merge --continue
gmff=git merge --ff-only
gms=git merge --squash
gmom=git merge "origin/$(git_main_branch)"
gmum=git merge "upstream/$(git_main_branch)"
gmtl=git mergetool --no-prompt
gmtlvim=git mergetool --no-prompt --tool=vimdiff
gl=git pull
gpr=git pull --rebase
gprv=git pull --rebase --verbose
gpra=git pull --rebase --autostash
gprav=git pull --rebase --autostash --verbose
gprom=git pull --rebase origin "$(git_main_branch)"
gpromi=git pull --rebase=interactive origin "$(git_main_branch)"
gprum=git pull --rebase upstream "$(git_main_branch)"
gprumi=git pull --rebase=interactive upstream "$(git_main_branch)"
ggpull=git pull origin "$(git_current_branch)"
gluc=git pull upstream "$(git_current_branch)"
glum=git pull upstream "$(git_main_branch)"
gp=git push
gpd=git push --dry-run
gpf=git push --force-with-lease --force-if-includes
gpf!=git push --force
gpv=git push --verbose
gpsup=git push --set-upstream origin "$(git_current_branch)"
gpsupf=git push --set-upstream origin "$(git_current_branch)" --force-with-lease --force-if-includes
gpoat=git push origin --all && git push origin --tags
gpod=git push origin --delete
ggpush=git push origin "$(git_current_branch)"
gpu=git push upstream
grb=git rebase
grba=git rebase --abort
grbc=git rebase --continue
grbi=git rebase --interactive
grbo=git rebase --onto
grbs=git rebase --skip
grbd=git rebase "$(git_develop_branch)"
grbm=git rebase "$(git_main_branch)"
grbom=git rebase "origin/$(git_main_branch)"
grbum=git rebase "upstream/$(git_main_branch)"
grf=git reflog
gr=git remote
grv=git remote --verbose
gra=git remote add
grrm=git remote remove
grmv=git remote rename
grset=git remote set-url
grup=git remote update
grh=git reset
gru=git reset --
grhh=git reset --hard
grhk=git reset --keep
grhs=git reset --soft
groh=git reset "origin/$(git_current_branch)" --hard
gpristine=git reset --hard && git clean --force -dfx
gwipe=git reset --hard && git clean --force -df
grs=git restore
grss=git restore --source
grst=git restore --staged
grev=git revert
greva=git revert --abort
grevc=git revert --continue
grm=git rm
grmc=git rm --cached
gcount=git shortlog --summary --numbered
gsh=git show
gsps=git show --pretty=short --show-signature
gsta=git stash push
gstu=git stash push --include-untracked
gstall=git stash push --all
gstaa=git stash apply
gstc=git stash clear
gstd=git stash drop
gstl=git stash list
gstp=git stash pop
gsts=git stash show --patch
gst=git status
gss=git status --short
gsb=git status --short --branch
gsi=git submodule init
gsu=git submodule update
gsd=git svn dcommit
gsr=git svn rebase
gsw=git switch
gswc=git switch --create
gswd=git switch "$(git_develop_branch)"
gswm=git switch "$(git_main_branch)"
gta=git tag --annotate
gts=git tag --sign
gtv=git tag --sort=version:refname
gwt=git worktree
gwta=git worktree add
gwtls=git worktree list
gwtmv=git worktree move
gwtrm=git worktree remove
gwip=git add --all && git commit --no-verify --no-gpg-sign --message "--wip-- [skip ci]"
gunwip=git log --max-count=1 --format=%s | grep -q -e --wip-- && git reset HEAD~1
gk=gitk --all --branches &!
grt=cd "$(git rev-parse --show-toplevel || echo .)"
)pack";

constexpr std::string_view kDocker = R"pack(
dbl=docker build
dcin=docker container inspect
dcls=docker container ls
dclsa=docker container ls --all
dib=docker image build
dii=docker image inspect
dils=docker image ls
dipru=docker image prune --all
dipu=docker image push
dirm=docker image rm
dit=docker image tag
dlo=docker container logs
dnc=docker network create
dncn=docker network connect
dndcn=docker network disconnect
dni=docker network inspect
dnls=docker network ls
dnrm=docker network rm
dpo=docker container port
dps=docker ps
dpsa=docker ps --all
dpu=docker pull
dr=docker container run
drit=docker container run --interactive --tty
drm=docker container rm
drm!=docker container rm --force
drs=docker container restart
dst=docker container start
dsta=docker stop $(docker ps --quiet)
dstp=docker container stop
dsts=docker stats
dtop=docker top
dvi=docker volume inspect
dvls=docker volume ls
dvprune=docker volume prune
dxc=docker container exec
dxcit=docker container exec --interactive --tty
)pack";

constexpr std::string_view kDockerCompose = R"pack(
dco=docker compose
dcb=docker compose build
dcdn=docker compose down
dce=docker compose exec
dck=docker compose kill
dcl=docker compose logs
dclf=docker compose logs --follow
dclF=docker compose logs --follow --tail 0
dcps=docker compose ps
dcpull=docker compose pull
dcr=docker compose run
dcrestart=docker compose restart
dcrm=docker compose rm
dcstart=docker compose start
dcstop=docker compose stop
dcup=docker compose up
dcupb=docker compose up --build
dcupd=docker compose up --detach
dcupdb=docker compose up --detach --build
)pack";

constexpr std::string_view kKubectl = R"pack(
k=kubectl
kaf=kubectl apply -f
keti=kubectl exec -t -i
kcp=kubectl cp
kpf=kubectl port-forward
kga=kubectl get all
kgaa=kubectl get all --all-namespaces
kcuc=kubectl config use-context
kcsc=kubectl config set-context
kcdc=kubectl config delete-context
kccc=kubectl config current-context
kcgc=kubectl config get-contexts
kcn=kubectl config set-context --current --namespace
kdel=kubectl delete
kdelf=kubectl delete -f
kge=kubectl get events --sort-by=.lastTimestamp
kgew=kubectl get events --sort-by=.lastTimestamp --watch
kgp=kubectl get pods
kgpl=kubectl get pods -l
kgpn=kubectl get pods -n
kgpw=kubectl get pods --watch
kgpwide=kubectl get pods -o wide
kgpall=kubectl get pods --all-namespaces -o wide
kep=kubectl edit pods
kdp=kubectl describe pods
kdelp=kubectl delete pods
kgs=kubectl get svc
kgsa=kubectl get svc --all-namespaces
kgsw=kubectl get svc --watch
kgswide=kubectl get svc -o wide
kes=kubectl edit svc
kds=kubectl describe svc
kdels=kubectl delete svc
kgi=kubectl get ingress
kgia=kubectl get ingress --all-namespaces
kei=kubectl edit ingress
kdi=kubectl describe ingress
kdeli=kubectl delete ingress
kgns=kubectl get namespaces
kens=kubectl edit namespace
kdns=kubectl describe namespace
kdelns=kubectl delete namespace
kgcm=kubectl get configmaps
kgcma=kubectl get configmaps --all-namespaces
kecm=kubectl edit configmap
kdcm=kubectl describe configmap
kdelcm=kubectl delete configmap
kgsec=kubectl get secret
kgseca=kubectl get secret --all-namespaces
kdsec=kubectl describe secret
kdelsec=kubectl delete secret
kgd=kubectl get deployment
kgda=kubectl get deployment --all-namespaces
kgdw=kubectl get deployment --watch
kgdwide=kubectl get deployment -o wide
ked=kubectl edit deployment
kdd=kubectl describe deployment
kdeld=kubectl delete deployment
ksd=kubectl scale deployment
krsd=kubectl rollout status deployment
kgrs=kubectl get replicaset
kdrs=kubectl describe replicaset
kers=kubectl edit replicaset
krh=kubectl rollout history
kru=kubectl rollout undo
kgss=kubectl get statefulset
kgssa=kubectl get statefulset --all-namespaces
kgssw=kubectl get statefulset --watch
kgsswide=kubectl get statefulset -o wide
kess=kubectl edit statefulset
kdss=kubectl describe statefulset
kdelss=kubectl delete statefulset
ksss=kubectl scale statefulset
krsss=kubectl rollout status statefulset
kl=kubectl logs
kl1h=kubectl logs --since 1h
kl1m=kubectl logs --since 1m
kl1s=kubectl logs --since 1s
klf=kubectl logs -f
klf1h=kubectl logs --since 1h -f
klf1m=kubectl logs --since 1m -f
klf1s=kubectl logs --since 1s -f
kgno=kubectl get nodes
kgnosl=kubectl get nodes --show-labels
keno=kubectl edit node
kdno=kubectl describe node
kdelno=kubectl delete node
kgpvc=kubectl get pvc
kgpvca=kubectl get pvc --all-namespaces
kgpvcw=kubectl get pvc --watch
kepvc=kubectl edit pvc
kdpvc=kubectl describe pvc
kdelpvc=kubectl delete pvc
kdsa=kubectl describe sa
kdelsa=kubectl delete sa
kgds=kubectl get daemonset
kgdsa=kubectl get daemonset --all-namespaces
kgdsw=kubectl get daemonset --watch
keds=kubectl edit daemonset
kdds=kubectl describe daemonset
kdelds=kubectl delete daemonset
kgcj=kubectl get cronjob
kecj=kubectl edit cronjob
kdcj=kubectl describe cronjob
kdelcj=kubectl delete cronjob
kgj=kubectl get job
kej=kubectl edit job
kdj=kubectl describe job
kdelj=kubectl delete job
)pack";

constexpr std::string_view kNpm = R"pack(
npmg=npm install --global
npmS=npm install --save
npmD=npm install --save-dev
npmF=npm install --force
npmO=npm outdated
npmU=npm update
npmV=npm --version
npmL=npm list
npmL0=npm list --depth=0
npmst=npm start
npmt=npm test
npmR=npm run
npmP=npm publish
npmI=npm init
npmi=npm info
npmSe=npm search
npmrd=npm run dev
npmrb=npm run build
)pack";

constexpr std::string_view kBrew = R"pack(
ba=brew autoremove
bci=brew info --cask
bcin=brew install --cask
bcl=brew list --cask
bcn=brew cleanup
bco=brew outdated --cask
bcrin=brew reinstall --cask
bcubc=brew upgrade --cask && brew cleanup
bcubo=brew update && brew outdated --cask
bcup=brew upgrade --cask
bdr=brew doctor
bfu=brew upgrade --formula
bi=brew install
bl=brew list
bo=brew outdated
brewp=brew pin
brews=brew list -1
brewsp=brew list --pinned
bs=brew search
bsl=brew services list
bsoff=brew services stop
bsoffa=brew services stop --all
bson=brew services start
bsona=brew services start --all
bsr=brew services run
bsra=brew services run --all
bu=brew update
bubo=brew update && brew outdated
bubu=brew update && brew outdated && brew upgrade && brew cleanup
bubug=brew update && brew outdated && brew upgrade --greedy && brew cleanup
bugbc=brew upgrade --greedy && brew cleanup
bup=brew upgrade
buz=brew uninstall --zap
)pack";

struct pack_source {
	std::string_view name;
	std::string_view about;
	std::string_view lines;
	bool wants_functions = false;
};
constexpr std::string_view kNoAliases = "\n";
constexpr pack_source kSources[] = {
	{"brew", "Homebrew: bi installs, bubu brings everything up to date", kBrew},
	{"colored-man-pages", "man in colours: bold, underlined and marked text", kNoAliases},
	{"copybuffer", "Ctrl-O copies the line being typed", kNoAliases},
	{"dirhistory", "Alt-Left and Alt-Right in the directories, Alt-Up, Alt-Down", kNoAliases},
	{"docker", "containers, images, networks and volumes: dps, drit, dxcit", kDocker},
	{"docker-compose", "docker compose: dcupd, dclf, dcdn", kDockerCompose},
	{"git", "gst, gco, gcmsg, gp and the others", kGit, true},
	{"kubectl", "k, and get, describe, edit and delete by kind: kgp, kdp", kKubectl},
	{"npm", "npm: npmR runs a script, npmD adds a development package", kNpm},
	{"sudo", "Esc Esc puts sudo in front of the line, or takes it away", kNoAliases},
};
static_assert(kSources[kColoredManPages].name == "colored-man-pages" &&
              kSources[kCopyBuffer].name == "copybuffer" && kSources[kDirHistory].name == "dirhistory" &&
              kSources[kSudo].name == "sudo");
static_assert(std::size(kSources) == kPacks && kPacks <= sizeof(pack_set) * 8);

// A NAME AS TWO NUMBERS, its bytes from the top and zeroes behind them, so that
// comparing two names is comparing numbers.
constexpr std::size_t kLongestName = 16;
struct name_key {
	std::uint64_t high = 0;
	std::uint64_t low = 0;
	friend constexpr bool operator==(const name_key&, const name_key&) = default;
	friend constexpr auto operator<=>(const name_key&, const name_key&) = default;
};
constexpr name_key key_of(std::string_view name) noexcept {
	name_key key;
	for (std::size_t i = 0; i < name.size(); ++i) {
		std::uint64_t& half = i < 8 ? key.high : key.low;
		half |= std::uint64_t{static_cast<unsigned char>(name[i])} << (56 - 8 * (i & 7));
	}
	return key;
}

template <typename Each>
constexpr void each_line(std::string_view lines, Each each) {
	for (std::size_t at = 1; at < lines.size();) {
		const std::size_t end = lines.find('\n', at);
		const std::string_view line = lines.substr(at, end - at);
		const std::size_t equals = line.find('=');
		each(line.substr(0, equals), line.substr(equals + 1));
		at = end + 1;
	}
}

consteval std::size_t count_rows() {
	std::size_t count = 0;
	for (const pack_source& one : kSources)
		for (const char c : one.lines.substr(1))
			count += c == '\n' ? 1 : 0;
	return count;
}
consteval std::size_t count_bytes() {
	std::size_t bytes = 0;
	for (const pack_source& one : kSources)
		bytes += one.lines.size() - 1;
	return bytes;  // one for each `=` and each newline too: the two lengths' room
}
constexpr std::size_t kRows = count_rows();
constexpr std::size_t kTextBytes = count_bytes() - 2 * kRows;

struct sorted_row {
	name_key key;
	std::string_view name;
	std::string_view text;
	std::uint8_t pack = 0;
};
consteval std::array<sorted_row, kRows> sorted_rows() {
	std::array<sorted_row, kRows> rows{};
	std::size_t at = 0;
	for (std::size_t p = 0; p < kPacks; ++p)
		each_line(kSources[p].lines, [&](std::string_view name, std::string_view text) {
			rows[at++] = {key_of(name), name, text, static_cast<std::uint8_t>(p)};
		});
	std::sort(rows.begin(), rows.end(),
	          [](const sorted_row& a, const sorted_row& b) { return a.key < b.key; });
	return rows;
}
constexpr std::array<sorted_row, kRows> kSorted = sorted_rows();

consteval bool well_formed() {
	std::uint32_t letters = 0;
	for (std::size_t i = 0; i < kRows; ++i) {
		const sorted_row& one = kSorted[i];
		if (one.name.empty() || one.name.size() > kLongestName || one.text.empty())
			return false;
		if (one.name[0] < 'a' || one.name[0] > 'z')
			return false;
		if (i != 0 && kSorted[i - 1].key == one.key)
			return false;
		letters |= 1u << (one.name[0] & 31);
	}
	return letters == kLetters;
}
static_assert(well_formed(), "a name twice, too long or without a letter first, or kLetters is not theirs");

// What the program holds. The keys come first and by themselves: a search that finds
// nothing reads them and nothing else.
struct table {
	name_key keys[kRows]{};
	std::uint32_t letters[kPacks]{};
	std::uint16_t counts[kPacks]{};
	bool wants_functions[kPacks]{};
	std::uint8_t packs[kRows]{};
	std::uint8_t name_sizes[kRows]{};
	std::uint16_t starts[kRows + 1]{};  // of the name, with its text right behind it
	char pack_names[kPacks][20]{};
	char abouts[kPacks][64]{};
	char text[kTextBytes]{};
};
static_assert(kTextBytes < 0x10000);

consteval table make_table() {
	table t;
	std::size_t at = 0;
	for (std::size_t i = 0; i < kRows; ++i) {
		const sorted_row& one = kSorted[i];
		t.keys[i] = one.key;
		t.letters[one.pack] |= 1u << (one.name[0] & 31);
		++t.counts[one.pack];
		t.packs[i] = one.pack;
		t.name_sizes[i] = static_cast<std::uint8_t>(one.name.size());
		t.starts[i] = static_cast<std::uint16_t>(at);
		for (const char c : one.name)
			t.text[at++] = c;
		for (const char c : one.text)
			t.text[at++] = c;
	}
	t.starts[kRows] = static_cast<std::uint16_t>(at);
	for (std::size_t p = 0; p < kPacks; ++p) {
		t.wants_functions[p] = kSources[p].wants_functions;
		// The last byte stays zero: one that is too long does not compile.
		for (std::size_t i = 0; i < kSources[p].name.size(); ++i)
			t.pack_names[p][i] = kSources[p].name[i];
		for (std::size_t i = 0; i < kSources[p].about.size(); ++i)
			t.abouts[p][i] = kSources[p].about[i];
	}
	return t;
}

// IN A SECTION OF ITS OWN, so that it lies between no two things a start reads.
#if defined(__APPLE__)
[[gnu::section("__TEXT,__alias_packs")]]
#else
[[gnu::section(".rodata.alias_packs")]]
#endif
constexpr table kTable = make_table();

} // namespace

pack_info pack(std::size_t index) noexcept {
	return {kTable.pack_names[index], kTable.abouts[index], kTable.counts[index],
	        kTable.wants_functions[index]};
}

std::size_t pack_named(std::string_view name) noexcept {
	for (std::size_t p = 0; p < kPacks; ++p)
		if (name == kTable.pack_names[p])
			return p;
	return kNone;
}

std::uint32_t letters_of(pack_set on) noexcept {
	std::uint32_t letters = 0;
	for (std::size_t p = 0; p < kPacks; ++p)
		if ((on >> p & 1) != 0)
			letters |= kTable.letters[p];
	return letters;
}

std::size_t rows() noexcept { return kRows; }

row_info row(std::size_t index) noexcept {
	const std::size_t start = kTable.starts[index];
	const std::size_t name = kTable.name_sizes[index];
	return {{kTable.text + start, name},
	        {kTable.text + start + name, kTable.starts[index + 1] - start - name},
	        kTable.packs[index]};
}

std::size_t find(std::string_view name) noexcept {
	if (name.empty() || name.size() > kLongestName)
		return kNone;
	const name_key key = key_of(name);
	std::size_t from = 0;
	for (std::size_t left = kRows; left > 1;) {
		const std::size_t half = left / 2;
		from += key < kTable.keys[from + half] ? 0 : half;
		left -= half;
	}
	return kTable.keys[from] == key ? from : kNone;
}

bool owns(std::string_view text) noexcept {
	const auto at = reinterpret_cast<std::uintptr_t>(text.data());
	const auto start = reinterpret_cast<std::uintptr_t>(kTable.text);
	return at >= start && at - start < kTextBytes;
}

} // namespace lesh::runtime::alias_packs
