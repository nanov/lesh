#include "ui/suitable_files.h"

#include "leshtl/vector.h"

#include <iterator>
#include <span>

namespace lesh::ui {
namespace {

// One line of the table. Every field is a list of words.
struct suits_row {
	std::string_view commands;
	std::string_view under;    // the subcommands it is about; none: the command
	std::string_view options;  // whose value it is; none: the operands
	std::string_view suits;    // none: the options take no value
	bool first = false;        // only the first operand: the rest are a program's own
};

constexpr std::string_view kArchives =
	".tar .tar.gz .tgz .tar.bz2 .tbz .tbz2 .tar.xz .txz .tar.zst .tzst .tar.lz .tar.lz4 .tar.Z .taz";
constexpr std::string_view kSevenZip = ".7z .zip .rar .tar .gz .tgz .bz2 .xz .zst .iso .cab .jar .dmg";
constexpr std::string_view kShell = ".sh .bash .zsh .ksh .lesh";
constexpr std::string_view kScript = ".js .mjs .cjs .ts .mts .cts";
constexpr std::string_view kWeb = ".ts .tsx .js .jsx .mjs .cjs .mts .cts .vue .svelte";
constexpr std::string_view kYaml = ".yaml .yml .json";
constexpr std::string_view kImages =
	".png .jpg .jpeg .gif .webp .svg .bmp .tif .tiff .heic .avif .ico .psd .pdf";
constexpr std::string_view kMedia =
	".mp4 .mkv .mov .webm .avi .m4v .mpg .mpeg .ts .mp3 .m4a .flac .wav .ogg .opus .aac .aiff";
constexpr std::string_view kSound = ".wav .mp3 .m4a .flac .ogg .opus .aac .aiff .aif";

constexpr suits_row kRows[] = {
	// Archives.
	{"tar gtar bsdtar", "", "-f --file", kArchives},
	{"tar gtar bsdtar", "", "-x -t -c -r -u -v -z -j -J -p -k -a -m -O -h", ""},
	{"tar gtar bsdtar",
	 "x xf xvf xfv xzf xvzf xzvf xjf xvjf xjvf xJf xvJf xJvf t tf tvf tzf tvzf tzvf tjf tvjf tJf tvJf",
	 "", kArchives, true},
	{"extract", "", "",
	 ".tar .gz .tgz .taz .Z .bz2 .tbz .tbz2 .xz .txz .lzma .zst .tzst .lz .lz4 .br .lrz .zip .jar .war .ear "
	 ".aar .apk .ipa .ipsw .xpi .crx .vsix .whl .epub .nupkg .rar .7z .cab .exe .iso .xar .pkg .cpio .rpm "
	 ".deb .crate .gem"},
	{"extract", "", "-t --to-directory -r --remove", ""},
	{"unzip zipinfo", "", "", ".zip .jar .war .apk .ipa .xpi .whl .epub", true},
	{"gunzip gzcat zcat gzless zless zgrep", "", "", ".gz .tgz .Z .taz"},
	{"bunzip2 bzcat bzless bzgrep", "", "", ".bz2 .tbz .tbz2"},
	{"unxz xzcat unlzma lzcat xzless xzgrep", "", "", ".xz .txz .lzma"},
	{"unzstd zstdcat zstdless zstdgrep", "", "", ".zst .tzst"},
	{"unlz4 lz4cat", "", "", ".lz4"},
	{"unrar rar", "e l lb lt p t v vb vt x", "", ".rar", true},
	{"7z 7za 7zz 7zr", "e l t x", "", kSevenZip, true},
	{"unar lsar", "", "", kSevenZip},
	{"hdiutil", "attach mount info verify imageinfo detach convert", "", ".dmg .iso .sparseimage .sparsebundle"},
	{"dpkg", "", "-i --install -I --info -c --contents", ".deb"},
	{"apt apt-get", "install", "", ".deb"},
	{"rpm", "", "", ".rpm"},
	{"installer", "", "-pkg -package", ".pkg"},
	{"gem", "install push", "", ".gem"},
	// C and its kin.
	{"cc gcc clang", "", "", ".c .cc .cpp .cxx .m .mm .s"},
	{"c++ g++ clang++", "", "", ".cc .cpp .cxx .c++ .mm .c"},
	{"clang-format clang-tidy", "", "", ".c .cc .cpp .cxx .h .hh .hpp .hxx .m .mm"},
	{"as nasm yasm", "", "", ".s .asm .nasm"},
	{"cmake", "", "-P", ".cmake"},
	{"ninja", "", "-f", ".ninja"},
	{"make gmake", "", "-f --file --makefile", "Makefile makefile GNUmakefile .mk"},
	// JavaScript and TypeScript.
	{"tsc", "", "-p --project -b --build", ".json"},
	{"tsc ts-node tsx", "", "", ".ts .tsx .mts .cts"},
	{"node nodejs", "", "", kScript, true},
	{"node nodejs", "", "-r --require --import", kScript},
	{"deno", "run test check fmt lint bench compile serve", "", kWeb},
	{"eslint biome", "", "", kWeb},
	// Other languages.
	{"python python3 pypy pypy3 ipython", "", "", ".py .pyw", true},
	{"black mypy pyright flake8 pylint isort autopep8 yapf pytest", "", "", ".py .pyi"},
	{"ruff", "check format", "", ".py .pyi"},
	{"uv", "run", "", ".py", true},
	{"pip pip3", "", "-r --requirement -c --constraint", ".txt .in"},
	{"pip pip3", "install", "", ".whl .tar.gz"},
	{"pip pip3", "install", "-r --requirement -c --constraint", ".txt .in"},
	{"ruby", "", "", ".rb", true},
	{"irb rspec rubocop", "", "", ".rb"},
	{"perl", "", "", ".pl .pm .t", true},
	{"prove", "", "", ".t"},
	{"php", "", "", ".php", true},
	{"lua luajit", "", "", ".lua", true},
	{"luac stylua luacheck", "", "", ".lua"},
	{"java", "", "", ".java .jar", true},
	{"java", "", "-jar", ".jar"},
	{"javac", "", "", ".java"},
	{"jar", "tf xf tvf xvf", "", ".jar .war", true},
	{"kotlin", "", "", ".kts .kt .jar", true},
	{"kotlinc ktlint", "", "", ".kt .kts"},
	{"scala", "", "", ".scala .sc .jar", true},
	{"scalac scalafmt", "", "", ".scala .sc"},
	{"groovy", "", "", ".groovy", true},
	{"go", "run", "", ".go", true},
	{"go", "build vet fmt test", "", ".go"},
	{"gofmt goimports", "", "", ".go"},
	{"rustc rustfmt", "", "", ".rs"},
	{"zig", "run build-exe build-lib build-obj test fmt ast-check", "", ".zig"},
	{"swift", "", "", ".swift", true},
	{"swiftc swiftlint swiftformat", "", "", ".swift"},
	{"ghc ormolu hlint", "", "", ".hs .lhs"},
	{"runghc runhaskell", "", "", ".hs .lhs", true},
	{"ocaml ocamlc ocamlopt ocamlformat", "", "", ".ml .mli"},
	{"elixir", "", "", ".exs .ex", true},
	{"elixirc", "", "", ".ex"},
	{"erlc", "", "", ".erl"},
	{"Rscript", "", "", ".R", true},
	{"julia", "", "", ".jl", true},
	{"dart", "run", "", ".dart", true},
	{"protoc", "", "", ".proto"},
	{"flatc", "", "", ".fbs"},
	{"wat2wasm", "", "", ".wat"},
	{"wasm2wat wasmtime wasmer", "", "", ".wasm .wat"},
	{"awk gawk mawk", "", "-f --file", ".awk"},
	{"sed gsed", "", "-f --file", ".sed"},
	// Shells.
	{"sh bash zsh dash ksh lesh yash", "", "", kShell, true},
	{"source .", "", "", kShell, true},
	{"shellcheck shfmt", "", "", kShell},
	{"fish", "", "", ".fish", true},
	{"fish_indent", "", "", ".fish"},
	{"osascript osacompile", "", "", ".applescript .scpt .js"},
	// Data and documents.
	{"jq gojq", "", "", ".json .jsonl .ndjson"},
	{"yq yamllint", "", "", ".yaml .yml .json"},
	{"xmllint", "", "", ".xml .xsd .xsl .svg .html"},
	{"xsltproc", "", "", ".xsl .xslt .xml"},
	{"plutil", "", "", ".plist .json"},
	{"csvlook csvcut csvgrep csvstat csvsql mlr xsv qsv", "", "", ".csv .tsv"},
	{"sqlite3 litecli", "", "", ".db .sqlite .sqlite3 .db3", true},
	{"duckdb", "", "", ".duckdb .db", true},
	{"psql", "", "-f --file", ".sql"},
	{"pdflatex xelatex lualatex latex tex latexmk", "", "", ".tex .ltx"},
	{"bibtex biber", "", "", ".aux .bcf"},
	{"typst", "compile watch fonts", "", ".typ"},
	{"pandoc", "", "", ".md .markdown .rst .tex .html .docx .org .ipynb"},
	{"glow mdcat", "", "", ".md .markdown"},
	{"asciidoctor", "", "", ".adoc .asciidoc"},
	{"pdftotext pdfinfo pdfimages pdftoppm pdfunite qpdf mutool zathura", "", "", ".pdf"},
	{"ps2pdf", "", "", ".ps .eps", true},
	{"dot neato fdp sfdp twopi circo", "", "", ".dot .gv"},
	{"gpg", "", "--import --verify --decrypt -d", ".asc .gpg .sig"},
	{"patch", "", "-i --input", ".patch .diff"},
	{"git", "apply am", "", ".patch .diff .mbox"},
	{"sass", "", "", ".scss .sass"},
	{"lessc", "", "", ".less"},
	// Pictures, sound, film.
	{"ffmpeg", "", "-i", kMedia},
	{"ffplay ffprobe mpv vlc mplayer iina mediainfo yt-dlp", "", "", kMedia},
	{"afplay play sox lame flac", "", "", kSound},
	{"convert magick identify mogrify sips gimp feh imv chafa viu exiftool", "", "", kImages},
	{"cwebp jpegoptim optipng pngcrush oxipng pngquant", "", "", ".png .jpg .jpeg"},
	{"inkscape rsvg-convert svgo", "", "", ".svg"},
	// Machines.
	{"docker podman", "build", "-f --file", "Dockerfile Containerfile .dockerfile"},
	{"docker podman", "compose", "-f --file", ".yaml .yml"},
	{"docker-compose podman-compose", "", "-f --file", ".yaml .yml"},
	{"kubectl oc", "apply create delete replace diff get describe", "-f --filename", kYaml},
	{"helm", "install upgrade template lint", "-f --values", ".yaml .yml"},
	{"ansible-playbook ansible-lint", "", "", ".yml .yaml"},
	{"terraform tofu", "plan apply destroy refresh import", "-var-file", ".tfvars .json"},
	{"packer", "build validate fmt", "", ".hcl .json"},
};

// The words of `list`, one after the other.
[[nodiscard]] std::string_view next_word(std::string_view& list) noexcept {
	const std::string_view one = list.substr(0, list.find(' '));
	list.remove_prefix(one.size() == list.size() ? one.size() : one.size() + 1);
	return one;
}

[[nodiscard]] bool names(std::string_view list, std::string_view word) noexcept {
	while (!list.empty())
		if (next_word(list) == word)
			return true;
	return false;
}

[[nodiscard]] tl::unique<spec::command_spec> spec_for(std::string_view command) {
	tl::unique<spec::command_spec> none;
	std::size_t from = 0;
	while (from < std::size(kRows) && !names(kRows[from].commands, command))
		++from;
	if (from == std::size(kRows))
		return none;

	spec::builder b{command};
	struct child {
		std::string_view name;
		spec::builder::node_id node;
	};
	tl::vector<child> children;
	const auto say = [&](spec::builder::node_id at, const suits_row& row) {
		if (!row.options.empty()) {
			spec::index takes = spec::kNone;
			if (!row.suits.empty()) {
				takes = b.value(spec::file);
				b.suits(takes, row.suits);
			}
			for (std::string_view left = row.options; !left.empty();)
				(void)b.option(at, {next_word(left)}, {}, takes);
			return;
		}
		const spec::index v = b.value(spec::file);
		b.suits(v, row.suits);
		if (row.first)
			b.positional(at, v);
		else
			b.rest(at, v);
	};
	for (const suits_row& row : std::span{kRows}.subspan(from)) {
		if (!names(row.commands, command))
			continue;
		if (row.under.empty()) {
			say(spec::builder::root, row);
			continue;
		}
		for (std::string_view left = row.under; !left.empty();) {
			const std::string_view name = next_word(left);
			spec::builder::node_id at = spec::kNone;
			for (const child& one : children)
				if (one.name == name)
					at = one.node;
			if (at == spec::kNone) {
				at = b.subcommand(spec::builder::root, name);
				children.push_back({name, at});
			}
			say(at, row);
		}
	}
	return b.finish();
}

} // namespace

std::string_view suitable_files::for_word(const provider_request& request) {
	entry& known = _entries[request.command()];
	if (!known.looked) {
		known.looked = true;
		known.spec = spec_for(request.command());
	}
	if (known.spec == nullptr)
		return {};
	const spec::command_spec& one = *known.spec;
	spec::position at;
	spec::resolve(one, request.words, request.current, at);
	spec::index v = spec::kNone;
	if (at.what == spec::position::kind::option_value)
		v = one.option_at(at.option).value;
	else if (at.what == spec::position::kind::operand)
		v = one.operand_value(at.node, at.operand);
	return v == spec::kNone ? std::string_view{} : one.view(one.value_at(v).suits);
}

} // namespace lesh::ui
