// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

// Compile + behavior smoke for the C++ veneer. Full behavior is pinned by the C
// core's conformance runner; this just proves the typed surface builds and
// delegates correctly, so the header can't silently rot. Exit nonzero on a miss.

#ifndef SHCL_NO_FILE_IO
// The create race rows make a file right after a create-only save's check finds nothing (2026113010332686).
static void after_create_check(const char *path);
#define SHCL_AFTER_CREATE_CHECK(path) after_create_check(path)
#endif

#define SHCL_IMPLEMENTATION
#include "shcl.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#ifndef SHCL_NO_FILE_IO
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>   // _mkdir - windows' mkdir takes no mode argument
#include <sys/utime.h>  // an upgrade fixture pins a file's mtime
#else
#include <utime.h>      // an upgrade fixture pins a file's mtime
#endif
#endif

static int fails = 0;
/* The pipeline's status line for this file's one test, with its test ID. */
static const char *open_id, *open_name;
static void test_id(const char *id, const char *name) { open_id = id; open_name = name; } // NOLINT(bugprone-easily-swappable-parameters): the ID first, as in every runner's test_id
static int test_id_end(int failed) {
	std::printf("%-4s %s c++ %s\n", failed ? "FAIL" : "PASS", open_id, open_name);
	std::fflush(stdout);
	return failed ? 1 : 0;
}
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "veneer FAIL: %s (line %d)\n", #cond, __LINE__); fails++; } } while (0)

// A read's whole answer as text, so 2 threads' answers compare in one go.
static void put(std::string &o, const std::string &s) { o += '"'; o += s; o += "\" "; }
static void put(std::string &o, const char *s) { put(o, std::string(s)); }
static void put(std::string &o, bool b) { o += b ? "T " : "F "; }
static void put(std::string &o, std::size_t n) { o += std::to_string(n) + ' '; }
static void put(std::string &o, std::int64_t n) { o += std::to_string(n) + ' '; }
static void put(std::string &o, double v) { o += shcl::format_float(v) + ' '; }
static void put(std::string &o, std::chrono::milliseconds ms) { put(o, static_cast<std::int64_t>(ms.count())); }
static void put(std::string &o, shcl::Status s) { put(o, shcl::to_string(s)); }
static void put(std::string &o, shcl::SetStatus s) { put(o, shcl::to_string(s)); }
static void put(std::string &o, shcl::ValueKind k) { put(o, shcl::to_string(k)); }
static void put(std::string &o, shcl::Strictness s) { put(o, static_cast<std::int64_t>(s)); }
static void put(std::string &o, shcl::SaveResult r) { put(o, static_cast<std::int64_t>(r)); }
#ifndef SHCL_NO_FILE_IO
static void put(std::string &o, shcl::WriteStatus w) { put(o, shcl::to_string(w)); }
static void put(std::string &o, shcl::FileStatus f) { put(o, shcl::to_string(f)); }
#endif
static void put(std::string &o, const shcl::DateTime &dt) { put(o, dt.str()); }
static void put(std::string &o, const shcl::Diagnostic &d) { put(o, shcl::format_diagnostic(d)); }
static void put(std::string &o, const shcl::Field &f) { put(o, f.path); put(o, f.name); put(o, f.value); put(o, f.line); }
template <class T> static void put(std::string &o, const std::vector<T> &v);
template <class T> static void put(std::string &o, const shcl::Read<T> &r);
template <class A, class B> static void put(std::string &o, const std::pair<A, B> &p);
template <class... Ts> static void put(std::string &o, const std::tuple<Ts...> &t);
template <class T> static void put(std::string &o, const std::vector<T> &v) {
	o += "[ ";
	for (const auto &x : v) put(o, x);
	o += "] ";
}
template <class T> static void put(std::string &o, const shcl::Read<T> &r) { put(o, r.value); put(o, r.status); put(o, r.slots); }
template <class A, class B> static void put(std::string &o, const std::pair<A, B> &p) { put(o, p.first); put(o, p.second); }
template <class... Ts> static void put(std::string &o, const std::tuple<Ts...> &t) {
	std::apply([&o](const auto &...x) { (put(o, x), ...); }, t);
}
template <class... Ts> static std::string show(const Ts &...vs) {
	std::string o;
	(put(o, vs), ...);
	return o;
}

#ifndef SHCL_NO_FILE_IO
// Each thread saves to a file of its own. Only the slot is thread_local:
// mingw frees a thread_local's storage before its destructor runs (GCC bug
// 80816), so a thread_local std::string crashes the thread's exit.
static std::string saveBase;
static thread_local int saveSlot = -1;
static std::string save_path() { return saveBase + (saveSlot < 0 ? std::string("main") : std::to_string(saveSlot)) + ".shcl"; }
static std::string save_base() {
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	if (!tmp || !*tmp) tmp = "/tmp";
	return std::string(tmp) + "/shcl-veneer-threads-" + std::to_string(static_cast<long>(getpid())) + "-";
}
#endif

// spec.md says threads can share one Document for reads, since each const
// member holds the document's lock. A member that skips it races, which
// sanitize-c.bash's -fsanitize=thread build of this file reports.
static int reads_from_several_threads() {
	test_id("de1a5", "reads_from_several_threads");
	using D = shcl::Document;
#ifndef SHCL_NO_FILE_IO
	saveBase = save_base();
#endif
	const std::string src =
		"# the app\n"
		"name: demo\n"
		"port: 8080\n"
		"ratio: 3.5\n"
		"on: yes\n"
		"when: 2026-10-16T12:34:56Z\n"
		"tags: [red, green, blue]\n"
		"ports: [80, 443]\n"
		"ratios: [1.5, 2]\n"
		"flags: [yes, no]\n"
		"days: [2026-01-01, 2026-02-02]\n"
		"timeout: 30s\n"
		"cache: 64MiB\n"
		"notes: ~~~text\n"
		"\thello\n"
		"\t~~~\n"
		"site: a\n"
		"\t# the first\n"
		"\tport: 1\n"
		"site: b\n"
		"\tport: 2\n"
		"\"q n\": `raw`\n"
		"no colon here\n";
	// The bad type gives generate a fault to put on the schema.
	const std::string schemaSrc = "field: port\n\ttype: int\n\tmin: 1\nfield: site\nfield: site.port\n\ttype: int\nfield: name\nfield: ratio\n\ttype: bogus\n";
	auto parse = [&] { return D::parse_keep_lines(src, shcl::Strictness::Standard); };
	auto one = parse();
	// Strict, so strict_failed reads the diagnostics too.
	auto oneSchema = D::parse_with(schemaSrc, shcl::Strictness::Strict);

	std::vector<std::string> queries = {"", "nope", "site(*).port", "site(b).port", "site..port", "city[Boston]", "tags(*)"};
	for (const auto &p : one.paths()) queries.push_back(p);
	for (const auto &p : one.instance_paths()) queries.push_back(p);

	// Not const, for the save: it records what it wrote, so it is a write, but
	// it holds the lock all the same, and a parse has no file to record.
	using Call = std::function<std::string(D &, const D &)>;
	std::vector<Call> calls = {
		[](const D &d, const D &) { return show(d.to_canonical(), d.to_text_keep_lines(), d.strict_failed(), d.strictness()); },
		[](const D &d, const D &) { return show(d.paths(), d.instance_paths(), d.fields()); },
		[](const D &d, const D &) { return show(d.diagnostics(), d.error_count(), d.lost_count()); },
#ifndef SHCL_NO_FILE_IO
		[](D &d, const D &) {
			std::string o;
			const std::string savePath = save_path();
			shcl::WriteStatus why{};
			// The document records only its last save, which may be another
			// thread's to another path, so each save starts with nothing there
			// (2026110613470307).
			put(o, d.save_file(savePath, &why)); put(o, why); put(o, shcl::read_file(savePath));
			std::remove(savePath.c_str());
			put(o, d.save_file_lossy(savePath, &why)); put(o, why); put(o, shcl::read_file(savePath));
			std::remove(savePath.c_str());
			put(o, d.save_file_keep_lines(savePath, &why)); put(o, why); put(o, shcl::read_file(savePath));
			std::remove(savePath.c_str());
			return o;
		},
#endif
	};
	// The calls that read the schema. Fewer of them would seldom overlap, so
	// 2 go in with each query's.
	const std::vector<Call> schemaCalls = {
		// Both ways round, so the pair lock is taken in both orders at once.
		[](const D &d, const D &s) { return show(d.validate(s), s.validate(d)); },
		[&src](const D &, const D &s) { return show(D::load_and_validate_with(src, s, shcl::Strictness::Standard).diagnostics()); },
		// generate writes its faults onto the schema's diagnostics and takes
		// them off again, so these read the list. One each, as the next call
		// on the schema that locks hides an unlocked read before it.
		[](const D &, const D &s) { return show(shcl::generate(s)); },
		[](const D &, const D &s) { return show(s.diagnostics()); },
		[](const D &, const D &s) { return show(s.error_count()); },
		[](const D &, const D &s) { return show(s.strict_failed()); },
		[](const D &, const D &s) { return show(s.lost_count(), s.strictness()); },
		[&src](const D &, const D &s) {
			auto mine = D::parse(src);
			shcl::suppress_declared_repeats(s, mine);
			shcl::suppress_declared_reopens(s, mine);
			return show(mine.diagnostics());
		},
	};
	std::size_t nSchema = 0;
	// codeql[cpp/unused-local-variable] the lambdas below capture q
	for (const std::string &q : queries) {
		calls.push_back(schemaCalls[nSchema++ % schemaCalls.size()]);
		calls.push_back(schemaCalls[nSchema++ % schemaCalls.size()]);
		calls.push_back([q](const D &d, const D &) { return show(d.read_string(q), d.read_raw(q), d.read_raw_info(q), d.read_datetime_str(q), d.get_raw_or(q, "x"), d.get_raw_info_or(q, "x")); });
		calls.push_back([q](const D &d, const D &) { return show(d.read_int(q), d.read_float(q), d.read_bool(q), d.read_datetime(q), d.get_or<std::int64_t>(q, 7), d.get_or<std::string>(q, "x")); });
		calls.push_back([q](const D &d, const D &) { return show(d.read_string_array(q), d.read_int_array(q), d.read_float_array(q), d.read_bool_array(q), d.read_datetime_array(q), d.read_datetime_array_str(q)); });
		calls.push_back([q](const D &d, const D &) { return show(d.read_duration(q), d.read_size(q), d.get_duration_or(q, std::nullopt, std::chrono::milliseconds(7)), d.get_size_or(q, std::nullopt, false, 7)); });
		calls.push_back([q](const D &d, const D &) { return show(d.count(q), d.read_count(q), d.read_instances(q), d.read_children(q), d.instances(q), d.children(q), d.read_fields(q), d.read_child_fields(q)); });
		calls.push_back([q](const D &d, const D &) { return show(d.line(q), d.read_line(q), d.lines(q), d.read_lines(q), d.kind(q), d.read_kind(q), d.exists(q), d.read_exists(q), d.authored_name(q), d.read_authored_name(q)); });
		calls.push_back([q](const D &d, const D &) { return show(d.comments(q), d.read_comments(q), d.quoted(q), d.backtick(q), d.raw(q), d.read_raw_text(q), d.check_set_path(q)); });
	}
	std::vector<std::string> want;
	want.reserve(calls.size());
	for (const auto &call : calls) want.push_back(call(one, oneSchema));

	// A fresh pair each round, so the first reads that build the lookup index
	// race each other too.
	constexpr std::size_t nThreads = 8;
	for (int round = 0; round < 3; round++) {
		auto shared = parse();
		auto sharedSchema = D::parse_with(schemaSrc, shcl::Strictness::Strict);
		std::vector<std::string> bad(nThreads);
		std::vector<std::thread> threads;
		for (std::size_t t = 0; t < nThreads; t++) {
			threads.emplace_back([&, t] {
#ifndef SHCL_NO_FILE_IO
				saveSlot = static_cast<int>(t);
#endif
				// Each starts at a different call, so the first reads differ.
				for (std::size_t k = 0; k < calls.size(); k++) {
					const std::size_t i = (k + t * calls.size() / nThreads) % calls.size();
					if (calls[i](shared, sharedSchema) != want[i]) {
						bad[t] = "thread " + std::to_string(t) + ", call " + std::to_string(i) + ": got " + calls[i](shared, sharedSchema) + " want " + want[i];
						return;
					}
				}
			});
		}
		for (auto &th : threads) th.join();
		for (const auto &msg : bad) {
			if (msg.empty()) continue;
			std::fprintf(stderr, "veneer FAIL: round %d, %s\n", round, msg.c_str());
			fails++;
		}
	}
	return test_id_end(fails);
}

// Of 2 lines naming one format, the one naming it whole decides, wherever it is: beta1's `Format 3` in an info block above a `## SHCL format 3.0` stamp doesn't make the file a pin's, so the upgrade leaves it at any mtime (2026120517484212). The C runner's rows, through the veneer.
static int a_whole_stamp_beats_a_major_alone_or_a_pin_of_its_format() {
	test_id("dgab4", "a_whole_stamp_beats_a_major_alone_or_a_pin_of_its_format");
	const std::string block = "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0/project/spec.md\n##\n";
	const std::string beta1 = "##\n##    Format   3\n##    Syntax   https://github.com/yottacore/shcl/blob/v3.0.0-beta1/project/spec.md\n##\n";
	const std::string body = "t: \"a\\tb\"\nw: \"C:\\\\x\"\n";
	struct Row { std::string text; std::string want; };
	const Row rows[] = {
		{body + block + "## SHCL format 3.0\n", "3.0"},
		{body + beta1 + "## SHCL format 3.0\n", "3.0"},
		{"## SHCL format 3.0\n" + body + block, "3.0"},
		{"## SHCL format 3.0-a37\n" + body + "## SHCL format 3.0\n", "3.0"},
		// A pin's or 2.0's stamp is ignored since 2026120908123388, so it no longer decides over beta1's block or another line.
		// {block + body + "## SHCL format 3.0-1f8\n", "3.0-1f8"},
		// {"##    Format   3\n## SHCL format 3.0-a37\n" + body, "3.0-a37"},
		// {"##    Format   2\nx: 1\n## SHCL format 2.0\n", "2.0"},
	};
	const std::optional<std::int64_t> mtimes[] = {std::nullopt, 1790294400, 1791072000, 1796428800};
	for (const auto &r : rows) {
		for (const auto &mtime : mtimes) {
			CHECK(shcl::find_format(r.text, mtime) == r.want);
			if (r.want == "3.0") {
				const shcl::Upgrade up = shcl::upgrade_dated(r.text, mtime, std::nullopt, false);
				CHECK(up.current && up.text == r.text);
			}
		}
	}
	return test_id_end(fails);
}

// A stamp's number ranks as naming the format whole, or a pin, only spelled as it reads, so `3.00` or `03.0` beside a `3.0` stamp ranks as a major alone, and the order of a file's format lines never decides, but for 2 pins (2026120716044615). A newer format's name still wins either way. The C runner's rows but the load, through the veneer.
static int a_whole_stamp_beats_another_spelling_of_its_format() {
	test_id("dgay5", "a_whole_stamp_beats_another_spelling_of_its_format");
	const std::string body = "t: \"a\\tb\"\np: \"C:\\\\x\"\n";
	const std::optional<std::int64_t> mtimes[] = {std::nullopt, 1790294400, 1791201600, 1796428800};
	for (const char *odd : {"3.00", "03.0", "3.000", "0003.0", "03.00", "3.00-a37", "03.0-a37"}) {
		for (const std::string_view head : {shcl::STAMP_HEAD, shcl::FORMAT_LINE_HEAD}) {
			for (const bool below : {false, true}) {
				const std::string line = std::string(head) + odd + "\n";
				const std::string text = below ? body + "## SHCL format 3.0\n" + line : body + line + "## SHCL format 3.0\n";
				for (const auto &mtime : mtimes) {
					CHECK(shcl::find_format(text, mtime) == "3.0");
					const shcl::Upgrade up = shcl::upgrade_dated(text, mtime, std::nullopt, false);
					CHECK(up.current && up.text == text);
				}
			}
		}
	}
	const std::vector<std::string> spell = {"3", "3.0", "3.00", "03.0", "0003.0", "3.0-a37", "03.0-a37", "3.00-a37", "3.0-1f8", "3.1", "03.1", "1", "1.00", "01.0", "1.1", "1.01", "2", "2.0", "02.0"};
	const auto values = [](const std::string &t) {
		std::string out;
		std::size_t i = 0;
		while (i < t.size()) {
			std::size_t e = t.find('\n', i);
			e = e == std::string::npos ? t.size() : e + 1;
			if (t[i] != '#') out += t.substr(i, e - i);
			i = e;
		}
		return out;
	};
	for (std::size_t i = 0; i < spell.size(); i++) {
		for (std::size_t j = i + 1; j < spell.size(); j++) {
			if (spell[i] == "3.0-a37" && spell[j] == "3.0-1f8") continue;
			const std::string x = "## SHCL format " + spell[i] + "\n" + body + "## SHCL format " + spell[j] + "\n";
			const std::string y = "## SHCL format " + spell[j] + "\n" + body + "## SHCL format " + spell[i] + "\n";
			for (const auto &mtime : mtimes) {
				const shcl::Upgrade ux = shcl::upgrade_dated(x, mtime, std::nullopt, false), uy = shcl::upgrade_dated(y, mtime, std::nullopt, false);
				CHECK(shcl::find_format(x, mtime) == shcl::find_format(y, mtime));
				CHECK(ux.current == uy.current && values(ux.text) == values(uy.text));
			}
		}
	}
	for (const std::string &text : {body + "## SHCL format 3.1\n## SHCL format 3.0\n", body + "## SHCL format 3.0\n## SHCL format 3.1\n"}) {
		CHECK(!shcl::find_format(text, std::nullopt));
		CHECK(shcl::Document::parse(text).newer_format());
		CHECK(std::get<0>(shcl::Document::parse_keep_lines(text, shcl::Strictness::Standard).to_text_keep_lines()) == shcl::SaveResult::TooNew);
	}
	return test_id_end(fails);
}

// Only a stamp shcl has written decides a file's format: `## SHCL format 3.0`, `##    Format   3.0` and beta1's `##    Format   3`, or one naming a newer format. Any other stamp line, as an older format's, a pin's or another spelling, under either head and wherever it is, changes nothing the stamp read decides, beside each written stamp or none, at any mtime. Of written stamps the newest decides, and a newer format's beats them (2026120908123388). The C runner's rows, through the veneer.
static int a_written_stamp_decides_and_any_other_is_ignored() {
	test_id("dgddv", "a_written_stamp_decides_and_any_other_is_ignored");
	const std::string body = "l: a, b\nq: a,b\n";
	const std::optional<std::int64_t> times[] = {std::nullopt, 1787227200, 1791201600, 1796428800};
	const char *const ignored[] = {"2.0", "1.1", "1.0", "2", "1", "2.1", "0", "3.0-a37", "3.0-1f8", "3.0-zzz", "1.1-zzz", "3.00", "03.0"};
	const std::pair<std::string, std::string> bases[] = {{"", ""}, {"", "## SHCL format 3.0\n"}, {"##    Format   3\n", ""}, {"##    Format   3.0\n", ""}};
	std::size_t n = 0;
	for (const auto &[top, end] : bases) {
		for (const char *odd : ignored) {
			for (const std::string_view head : {shcl::STAMP_HEAD, shcl::FORMAT_LINE_HEAD}) {
				for (const bool first : {true, false}) {
					const std::string line = std::string(head) + odd + "\n";
					const std::string text = first ? line + top + body + end : top + body + line + end;
					const std::string control = first ? "# c\n" + top + body + end : top + body + "# c\n" + end;
					const auto a = shcl::read_format_version(text), b = shcl::read_format_version(control);
					CHECK(a.status == b.status && a.value == b.value);
					for (const auto &m : times) {
						n++;
						CHECK(shcl::find_format(text, m) == shcl::find_format(control, m));
						CHECK(shcl::unconverted_line(text, m) == shcl::unconverted_line(control, m));
						CHECK(shcl::upgrade_dated(text, m, std::nullopt, false).current == shcl::upgrade_dated(control, m, std::nullopt, false).current);
					}
				}
			}
		}
	}
	CHECK(n == 832);
	const std::string both = "## SHCL format 1.1-zzz\n" + body + "## SHCL format 2.1\n", none = "# c\n" + body + "# c\n";
	CHECK(shcl::read_format_version(both).status == shcl::Status::NotFound);
	for (const auto &m : times) CHECK(shcl::unconverted_line(both, m) == shcl::unconverted_line(none, m) && shcl::find_format(both, m) == shcl::find_format(none, m));
	const struct { std::string text; std::uint32_t major; bool newer; } rows[] = {
		{"##    Format   3\n" + body + "## SHCL format 3.0\n", 3, false},
		{"## SHCL format 3.0\n" + body + "## SHCL format 3.1\n", 3, true},
		{"## SHCL format 5.4\n" + body + "##    Format   3.0\n", 5, true},
		{"## SHCL format 2.0\n" + body + "## SHCL format 4\n", 4, true},
	};
	for (const auto &r : rows) {
		const auto st = shcl::read_format_version(r.text);
		CHECK(st.status == shcl::Status::Good && st.value == r.major);
		CHECK(shcl::Document::parse(r.text).newer_format() == r.newer);
		for (const auto &m : times) CHECK(r.newer ? !shcl::find_format(r.text, m) : shcl::find_format(r.text, m) == "3.0");
	}
	return test_id_end(fails);
}

/* codeql[cpp/commented-out-code] a test commented out with its reason below, since old tests aren't deleted */
// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
// // A stamp line naming no format shcl has, as `2.1` beside `2.0` or `1.10` beside `1.0`, ranks below one that names a format, in either order, so the real stamp decides. Alone it's still no stamp, and a newer format's name still wins (2026120723083867). The C runner's rows but the load, through the veneer.
// static int a_stamp_naming_no_format_never_outranks_a_real_one() {
// 	test_id("dgbn2", "a_stamp_naming_no_format_never_outranks_a_real_one");
// 	const std::string body = "l: a, b\nq: a,b\n";
// 	const std::int64_t recent = 1796428800;
// 	struct Row {
// 		std::string real;
// 		std::string_view head;
// 		std::string odd, want;
// 	};
// 	const Row rows[] = {
// 		{"2.0", shcl::STAMP_HEAD, "2.1", "2.0"},
// 		{"2.0", shcl::STAMP_HEAD, "2.01", "2.0"},
// 		{"2.0", shcl::STAMP_HEAD, "2.5", "2.0"},
// 		{"2.0", shcl::STAMP_HEAD, "02.1", "2.0"},
// 		{"2.0", shcl::FORMAT_LINE_HEAD, "2.1", "2.0"},
// 		{"2", shcl::STAMP_HEAD, "2.1", "2.0"},
// 		{"1.1", shcl::STAMP_HEAD, "1.2", "1.1"},
// 		{"1.1", shcl::FORMAT_LINE_HEAD, "1.2", "1.1"},
// 		{"1.0", shcl::STAMP_HEAD, "1.10", "1.0"},
// 		{"1.1", shcl::STAMP_HEAD, "2.1", "1.1"},
// 	};
// 	const auto values = [](const std::string &t) {
// 		std::string out;
// 		std::size_t i = 0;
// 		while (i < t.size()) {
// 			std::size_t e = t.find('\n', i);
// 			e = e == std::string::npos ? t.size() : e + 1;
// 			if (t[i] != '#') out += t.substr(i, e - i);
// 			i = e;
// 		}
// 		return out;
// 	};
// 	for (const Row &r : rows) {
// 		const std::string control = "## SHCL format " + r.real + "\n" + body;
// 		for (const bool real_first : {true, false}) {
// 			const std::string odd = std::string(r.head) + r.odd + "\n";
// 			const std::string text = real_first ? control + odd : odd + body + "## SHCL format " + r.real + "\n";
// 			const shcl::Read<std::uint32_t> st = shcl::read_format_version(text);
// 			CHECK(st.status == shcl::Status::Good && st.value == static_cast<std::uint32_t>(r.real[0] - '0'));
// 			CHECK(shcl::find_format(text, std::nullopt) == r.want);
// 			CHECK(shcl::find_format(text, recent) == r.want);
// 			CHECK(shcl::unconverted_line(text, recent) == std::optional<std::size_t>(2));
// 			const shcl::Upgrade up = shcl::upgrade_dated(text, recent, std::nullopt, false), was = shcl::upgrade_dated(control, recent, std::nullopt, false);
// 			CHECK(!up.current && values(up.text) == values(was.text));
// 		}
// 	}
// 	for (const char *odd : {"2.1", "1.2", "1.10"}) CHECK(!shcl::unconverted_line(body + "## SHCL format " + odd + "\n", recent));
// 	for (const std::string &text : {"## SHCL format 2.0\n" + body + "## SHCL format 3.1\n", "## SHCL format 3.1\n" + body + "## SHCL format 2.0\n"}) CHECK(!shcl::find_format(text, std::nullopt));
// 	return test_id_end(fails);
// }

/* codeql[cpp/commented-out-code] a test commented out with its reason below, since old tests aren't deleted */
// Taken out by 2026120908123388: only a stamp shcl wrote counts, so a stamp line of an older format or a pin no longer decides, and there's no rank left to pin. a_written_stamp_decides_and_any_other_is_ignored pins the rule.
// // A pin no row has, as `3.0-zzz`, names no format, so beside a real `2.0`, `1.1` or `3.0-a37` stamp it ranks below it in either order, across majors too. Alone it still counts (2026120814031676). The C runner's rows, through the veneer.
// static int a_major_3_stamp_naming_no_format_never_outranks_a_real_one() {
// 	test_id("dgbzp", "a_major_3_stamp_naming_no_format_never_outranks_a_real_one");
// 	const std::string body = "l: a, b\nq: a,b\n";
// 	const std::int64_t recent = 1796428800;
// 	for (const std::string real : {"2.0", "1.1", "3.0-a37"}) {
// 		for (const std::string odd : {"3.0-zzz", "3.0-a99", "3.0-1"}) {
// 			for (const bool real_first : {true, false}) {
// 				const std::string text = "## SHCL format " + (real_first ? real : odd) + "\n" + body + "## SHCL format " + (real_first ? odd : real) + "\n";
// 				const shcl::Read<std::uint32_t> st = shcl::read_format_version(text);
// 				CHECK(st.status == shcl::Status::Good && st.value == static_cast<std::uint32_t>(real[0] - '0'));
// 				CHECK(shcl::find_format(text, recent) == real);
// 				CHECK(shcl::unconverted_line(text, recent) == std::optional<std::size_t>(2));
// 			}
// 		}
// 	}
// 	CHECK(!shcl::unconverted_line(body + "## SHCL format 3.0-zzz\n", recent));
// 	return test_id_end(fails);
// }

// A text's format comes from its stamp, then its mtime, and the newest format
// they leave. Some of the C runner's rows, through the veneer.
static int a_file_format_comes_from_its_stamp_and_mtime() {
	test_id("dfgvh", "a_file_format_comes_from_its_stamp_and_mtime");
	CHECK(shcl::find_format("a: 1\n", std::nullopt) == "3.0");
	CHECK(shcl::find_format("a: 1\n", 1785758400) == "1.1");
	CHECK(shcl::find_format("a: 1\n##    Format   3\n", 1790553600) == "3.0-30d");
	CHECK(shcl::find_format("a: 1\n##    Format   3\n", 1788220800) == "3.0");
	// A pin's stamp is ignored, so the mtime decides (2026120908123388).
	CHECK(shcl::find_format("## SHCL format 3.0-231\n", 1784505600) == "1.0");
	CHECK(!shcl::find_format("## SHCL format 3.1\n", std::nullopt));
	return test_id_end(fails);
}

// upgrade finds the format as the load does, and makes over only a text whose
// steps to this format rewrite anything (2026111908444554). Some of the C
// runner's rows, through the veneer.
static int an_upgrade_converts_from_the_format_its_mtime_gives() {
	test_id("dfh0j", "an_upgrade_converts_from_the_format_its_mtime_gives");
	const std::string quote = "a: \"q\n";
	CHECK(shcl::upgrade(quote, std::nullopt, false).current);
	CHECK(shcl::upgrade_dated(quote, 1794268800, std::nullopt, false).current);
	const auto up = shcl::upgrade_dated(quote, 1785974400, std::nullopt, false);
	CHECK(!up.current && up.text == "a: '\"q'\n" + std::string(shcl::STAMP_LINE) + "\n");
	return test_id_end(fails);
}

// from names the format in place of the stamp and what find_format reads off
// it (2026111918111481). Some of the C runner's rows, through the veneer. A
// name holding a NUL names no format, as in the other bindings.
static int a_caller_names_the_format_with_from() {
	test_id("dfhhw", "a_caller_names_the_format_with_from");
	const std::int64_t nov10 = 1794268800;
	const std::string tab = "a: \"x\\ty\"\n";
	const std::string made = "a: \"x\xe2\x97\x89TAB\xe2\x97\x89y\"\n" + std::string(shcl::STAMP_LINE) + "\n";
	CHECK(shcl::upgrade_dated(tab, nov10, std::nullopt, false).current);
	const auto up = shcl::upgrade_dated(tab, nov10, "3.0-a37", false);
	CHECK(!up.current && up.text == made);
	CHECK(shcl::upgrade_dated(made, nov10, "3.0-a37", false).current);
	CHECK(shcl::upgrade_dated(tab, nov10, "4", false).bad_from);
	CHECK(shcl::upgrade_dated(tab, nov10, std::string_view("3.0-a37\0", 8), false).bad_from);
	return test_id_end(fails);
}

// A from that names no format converts nothing, and each call says so
// (2026112108444603). Some of the C runner's rows, through the veneer, and a
// name holding a NUL, which names no format either.
static int a_from_that_names_no_format_is_refused() {
	test_id("dfksv", "a_from_that_names_no_format_is_refused");
	const std::string text = "p: a,b\nq: \"C:\\new\"\n";
	CHECK(shcl::known_format("2.0") && shcl::known_format("2") && shcl::known_format("3.0-231"));
	CHECK(!shcl::upgrade(text, "2.0", false).bad_from);
	for (const std::string_view name : {std::string_view("1.2"), std::string_view("2.0.0"), std::string_view("4"), std::string_view("2.0\0", 4)}) {
		CHECK(!shcl::known_format(name));
		const auto up = shcl::upgrade_dated(text, 1794268800, name, false);
		CHECK(up.bad_from && !up.current && up.text == text && up.diagnostics.empty());
		const auto m = shcl::migrate_unstamped(text, name);
		CHECK(m.bad_from && !m.current && m.unfinished && m.text == text);
	}
#ifndef SHCL_NO_FILE_IO
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	const std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-badfrom-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	const std::string f = dir + "/f.shcl";
	CHECK(shcl::write_file_atomic(f, text) == shcl::WriteStatus::Ok);
	const auto up = shcl::upgrade_file(f, "2.0.0", false);
	CHECK(up.second && up.second->kind == shcl::UpgradeErrorKind::BadFrom);
	CHECK(shcl::read_file(f).first == text);
	shcl::LoadOptions opts;
	opts.migrate = true;
	opts.from = "2.0.0";
	const auto loaded = shcl::Document::load_file_opts(f, shcl::Strictness::Standard, opts);
	const auto ds = loaded.first.diagnostics();
	CHECK(loaded.second == shcl::FileStatus::HadErrors && !ds.empty() && ds[0].line == 0 && ds[0].code == "E030");
	CHECK(std::remove(f.c_str()) == 0);
#ifdef _WIN32
	CHECK(_rmdir(dir.c_str()) == 0);
#else
	CHECK(rmdir(dir.c_str()) == 0);
#endif
#endif
	return test_id_end(fails);
}

// migrate reads a caller's from as upgrade does, with no mtime, and takes that
// format's step; a pin's rewrite names this format whole, so a second run with
// the same pin leaves it alone (2026111919213927). Some of the C runner's rows,
// through the veneer.
static int migrate_reads_from_as_upgrade_does() {
	test_id("dfhjg", "migrate_reads_from_as_upgrade_does");
	const std::string tab = "a: \"x\\ty\"\n";
	const std::string made = "a: \"x\xe2\x97\x89TAB\xe2\x97\x89y\"\n" + std::string(shcl::FORMAT_LINE) + "\n";
	const auto m = shcl::migrate(tab, "3.0-a37");
	CHECK(!m.current && m.text == made);
	CHECK(shcl::migrate(made, "3.0-a37").current);
	CHECK(shcl::migrate(tab, "4").bad_from);
	CHECK(shcl::migrate(tab, "3.0").current);
	CHECK(shcl::migrate_unstamped(tab, "3.0-a37").text == "a: \"x\xe2\x97\x89TAB\xe2\x97\x89y\"\n");
	CHECK(shcl::migrate(tab, std::string_view("3.0-a37\0", 8)).bad_from);
	return test_id_end(fails);
}

// migrate says when the migration couldn't finish, so a caller of
// migrate_unstamped can leave the version line off too (2026111014552300).
// Some of the C runner's rows, through the veneer.
static int migrate_says_when_it_could_not_finish() {
	test_id("dfj8g", "migrate_says_when_it_could_not_finish");
	const std::string open = "notes: ```\nnever closed\n";
	CHECK(shcl::migrate_unstamped(open, "2.0").unfinished);
	CHECK(shcl::migrate(open, std::nullopt).unfinished);
	CHECK(shcl::migrate_unstamped("p: a,b\n", std::nullopt).unfinished);
	CHECK(!shcl::migrate_unstamped("notes: ```\nclosed\n```\n", "2.0").unfinished);
	CHECK(!shcl::migrate("b: 'C:\\temp'\n", "3.0").unfinished);
	return test_id_end(fails);
}

// Every text a save writes names this format: a stamp is rewritten where it
// is, with its own head, and a text with none gets one as its last line. A
// newer format's stamp stays, and so does a kept text that ends in a raw block
// left open. A merge leaves a layer's stamp out and keeps the base's last. The
// C runner's fixture, through the veneer.
static int a_save_names_this_format() {
	test_id("dfe66", "a_save_names_this_format");
	const std::string s(shcl::STAMP_LINE), f(shcl::FORMAT_LINE);
	const struct { std::string text, canonical, kept; } rows[] = {
		{"", s + "\n", s + "\n"},
		{"a:  1", "a: 1\n" + s + "\n", "a:  1\n" + s + "\n"},
		{"a: 1\r\nb: 2\r\n", "a: 1\nb: 2\n" + s + "\n", "a: 1\r\nb: 2\r\n" + s + "\r\n"},
		{"##    Format   3\na: 1\n", f + "\na: 1\n", f + "\na: 1\n"},
		// A 2.0 stamp is ignored since 2026120908123388.
		// {"a: 1\n\t## SHCL format 2.0\n", "a: 1\n\t" + s + "\n", "a: 1\n\t" + s + "\n"},
		// A stamp shcl never wrote, as a pin's, stays as typed and the save adds this format's (2026120908123388).
		{"## SHCL format 3.0-a37\na: 1\n", "## SHCL format 3.0-a37\na: 1\n" + s + "\n", "## SHCL format 3.0-a37\na: 1\n" + s + "\n"},
		{"a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 3.1\n"},
		{"a: ~~~\n\tx\n", "a:\n\t~~~\n\t\tx\n\t~~~\n" + s + "\n", "a: ~~~\n\tx\n"},
	};
	for (const auto &r : rows) {
		auto d = shcl::Document::parse_keep_lines(r.text, shcl::Strictness::Standard);
		CHECK(d.to_canonical() == r.canonical);
		// A newer format's text call refuses, as its save does
		// (2026111708542868); its canonical form still leaves the stamp.
		if (d.newer_format()) CHECK(d.to_text_keep_lines() == std::make_tuple(shcl::SaveResult::TooNew, std::string(), false));
		else CHECK(d.to_text_keep_lines() == std::make_tuple(shcl::SaveResult::Ok, r.kept, true));
	}
	auto m = shcl::Document::parse("a: 1\n" + s + "\n");
	m.merge(shcl::Document::parse("b: 2\n# end\n" + s + "\n"));
	CHECK(m.to_canonical() == "a: 1\nb: 2\n# end\n" + s + "\n");
	return test_id_end(fails);
}

#ifndef SHCL_NO_FILE_IO
// A save over the file a load read refuses when another program changed
// it since, writes nothing, and writes with force. A save over a file the
// document never read, a parse's included, is refused the same way, and
// nothing at the path is written (2026102910482342, 2026110613470307,
// 2026110907535001). The C runner's fixture, through the veneer.
static int a_save_over_a_file_changed_since_the_load_is_refused() {
	test_id("dekkn", "a_save_over_a_file_changed_since_the_load_is_refused");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-changed-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	auto put_text = [](const std::string &p, const std::string &t) { CHECK(shcl::write_file_atomic(p, t) == shcl::WriteStatus::Ok); };
	auto has = [](const std::string &p, const std::string &t) { return shcl::read_file(p) == std::make_pair(t, shcl::FileStatus::Clean); };
	shcl::SaveOptions force;
	force.force = true;
	shcl::SaveOptions keepForce;
	keepForce.keep_lines = keepForce.force = true;
	const std::string f = dir + "/f.shcl", n = dir + "/new.shcl", other = dir + "/other.shcl", renamed = dir + "/renamed.shcl";
	put_text(f, "a: 1\n");
	auto doc = shcl::Document::load_file(f).first;
	CHECK(doc.set_int("a", 2) == shcl::SetStatus::Ok);
	put_text(f, "a: 9\n");
	shcl::WriteStatus why = shcl::WriteStatus::Other;
	CHECK(doc.save_file(f, &why) == R::Changed && why == shcl::WriteStatus::Ok);
	CHECK(doc.save_file_lossy(f) == R::Changed);
	CHECK(has(f, "a: 9\n"));
	CHECK(doc.save_file_with(f, force) == std::make_pair(R::Ok, false));
	CHECK(has(f, "a: 2\n## SHCL format 3.0\n"));
	// The next save is checked against what that one wrote.
	CHECK(doc.set_int("a", 3) == shcl::SetStatus::Ok);
	CHECK(doc.save_file(f) == R::Ok && has(f, "a: 3\n## SHCL format 3.0\n"));
	// The same bytes written again are no change.
	put_text(f, "a: 3\n## SHCL format 3.0\n");
	CHECK(doc.save_file(f) == R::Ok);

	// The line-keeping save, and a link to the file, are checked too.
	put_text(f, "a: 1 # one\n");
	auto kept = shcl::Document::load_file_keep_lines(f, shcl::Strictness::Standard).first;
	CHECK(kept.set_int("a", 2) == shcl::SetStatus::Ok);
	put_text(f, "a: 9 # nine\n");
	CHECK(kept.save_file_keep_lines(f).first == R::Changed);
#ifndef _WIN32
	const std::string link = dir + "/link.shcl";
	CHECK(symlink(f.c_str(), link.c_str()) == 0);
	CHECK(kept.save_file_keep_lines(link).first == R::Changed);
#endif
	CHECK(has(f, "a: 9 # nine\n"));
	CHECK(kept.save_file_with(f, keepForce) == std::make_pair(R::Ok, true));
	CHECK(has(f, "a: 2 # one\n## SHCL format 3.0\n"));

	// Nothing at the path is no bytes to lose, so a file gone since the load
	// is written back, and a save-as to a new name is written, as an editor
	// writes them (2026110907535001). A file made where none was is a change.
	auto gone = shcl::Document::load_file(f).first;
	CHECK(gone.set_int("a", 4) == shcl::SetStatus::Ok);
	std::remove(f.c_str());
	CHECK(gone.save_file(f) == R::Ok && has(f, "a: 4  # one\n## SHCL format 3.0\n"));
	CHECK(gone.save_file(renamed) == R::Ok && has(renamed, "a: 4  # one\n## SHCL format 3.0\n"));
	auto [fresh, freshSt] = shcl::Document::load_file(n);
	CHECK(freshSt == shcl::FileStatus::NotFound);
	CHECK(fresh.set_int("a", 1) == shcl::SetStatus::Ok);
	put_text(n, "b: 2\n");
	CHECK(fresh.save_file(n) == R::Changed && has(n, "b: 2\n"));
	std::remove(n.c_str());
	CHECK(fresh.save_file(n) == R::Ok && has(n, "a: 1\n## SHCL format 3.0\n"));

	// A file the document never read is checked too: a save-as over it is
	// refused, and force writes it. The load's file still is.
	put_text(other, "z: 0\n");
	CHECK(gone.save_file(other) == R::Changed && has(other, "z: 0\n"));
	CHECK(gone.save_file_with(other, force).first == R::Ok);
	CHECK(gone.save_file(other) == R::Ok);
	put_text(f, "a: 8\n");
	CHECK(gone.save_file(f) == R::Changed && has(f, "a: 8\n"));
	// A parse read no file, so it writes only where nothing is, or over what
	// it wrote itself.
	auto parsed = shcl::Document::parse("a: 5\n");
	CHECK(parsed.save_file(other) == R::Changed);
	CHECK(parsed.save_file_with(other, force).first == R::Ok && has(other, "a: 5\n## SHCL format 3.0\n"));
	std::remove(f.c_str());
	CHECK(parsed.save_file(f) == R::Ok && parsed.save_file(f) == R::Ok && has(f, "a: 5\n## SHCL format 3.0\n"));
#ifndef _WIN32
	std::remove(link.c_str());
#endif
	std::remove(n.c_str());
	std::remove(other.c_str());
	std::remove(renamed.c_str());
	std::remove(f.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}
#endif

#ifndef SHCL_NO_FILE_IO
// Setup for the names case, through the OS rather than the library, so it also runs on the code before the fix. On windows P goes in the \\?\ form, which every call takes past MAX_PATH.
#ifdef _WIN32
static std::wstring vn_wide(const std::string &p) {
	std::string v = p.rfind("\\\\?\\", 0) == 0 ? p : "\\\\?\\" + p;
	for (char &c : v) if (c == '/') c = '\\';
	int n = MultiByteToWideChar(CP_UTF8, 0, v.c_str(), -1, nullptr, 0);
	std::wstring w(static_cast<std::size_t>(n > 0 ? n : 1), L'\0');
	if (n > 0) MultiByteToWideChar(CP_UTF8, 0, v.c_str(), -1, &w[0], n);
	w.resize(w.size() - 1);
	return w;
}
#endif
static void vn_mkdir(const std::string &p) {
#ifdef _WIN32
	CreateDirectoryW(vn_wide(p).c_str(), nullptr);
#else
	mkdir(p.c_str(), 0700);
#endif
}
static void vn_remove(const std::string &p) {
#ifdef _WIN32
	const std::wstring w = vn_wide(p);
	if (!DeleteFileW(w.c_str())) RemoveDirectoryW(w.c_str());
#else
	if (std::remove(p.c_str()) != 0) rmdir(p.c_str());
#endif
}
static bool vn_link(const std::string &p, const std::string &to) {
#ifdef _WIN32
	std::wstring wt(to.size() + 1, L'\0');
	int n = MultiByteToWideChar(CP_UTF8, 0, to.c_str(), -1, &wt[0], static_cast<int>(wt.size()));
	return n > 0 && CreateSymbolicLinkW(vn_wide(p).c_str(), wt.c_str(), 0x2 /* ALLOW_UNPRIVILEGED_CREATE */);
#else
	return symlink(to.c_str(), p.c_str()) == 0;
#endif
}
static bool vn_is_link(const std::string &p) {
#ifdef _WIN32
	DWORD a = GetFileAttributesW(vn_wide(p).c_str());
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
	struct stat st;
	return lstat(p.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
#endif
}
// SetFileTime on windows, since msvcrt's _utime goes through local time, and in winter set a summer date an hour late.
static void vn_mtime(const std::string &p, std::int64_t secs) {
#ifdef _WIN32
	HANDLE h = CreateFileW(vn_wide(p).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	const std::uint64_t t = static_cast<std::uint64_t>(secs * 10000000 + INT64_C(116444736000000000));
	FILETIME ft = {static_cast<DWORD>(t), static_cast<DWORD>(t >> 32)};
	CHECK(h != INVALID_HANDLE_VALUE && SetFileTime(h, nullptr, nullptr, &ft));
	if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
#else
	struct utimbuf times = {static_cast<time_t>(secs), static_cast<time_t>(secs)};
	CHECK(utime(p.c_str(), &times) == 0);
#endif
}
// The file's own mtime, read as shcl.h reads it: mingw's stat goes through local time, and in winter read a summer date an hour early.
static std::int64_t vn_file_mtime(const std::string &p) {
#ifdef _WIN32
	WIN32_FILE_ATTRIBUTE_DATA fa;
	if (!GetFileAttributesExW(vn_wide(p).c_str(), GetFileExInfoStandard, &fa)) return -1;
	const std::uint64_t t = (static_cast<std::uint64_t>(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
	return static_cast<std::int64_t>((t - UINT64_C(116444736000000000)) / 10000000);
#else
	struct stat sb;
	return stat(p.c_str(), &sb) == 0 ? static_cast<std::int64_t>(sb.st_mtime) : -1;
#endif
}

// The C runner's dfzq4, through the veneer, whose saves and upgrade_file hand the path to the C calls as given: every kind of name gives the short ASCII name's answer to the changed check, a create-only save over a file, a save through a link and upgrade by mtime (2026112914394950, 2026112914530390).
static int a_long_or_non_ascii_name_reads_and_saves_as_a_short_one() {
	test_id("dfzq5", "a_long_or_non_ascii_name_reads_and_saves_as_a_short_one");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	const std::string base = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-names-" + std::to_string((long)getpid());
	vn_mkdir(base);
	const char *const tails[] = {"", "\xc3\xa9", "\xe6\x97\xa5", "", ""};
#ifdef _WIN32
	const int kinds = 5;
#else
	const int kinds = 4;
#endif
	using R = shcl::SaveResult;
	const std::string dated = "b: \"x\\ty\"\n";
	std::string want;
	// Kind 0 is the short ASCII name, and its answers are the ones every other kind has to give.
	for (int k = 0; k < kinds; k++) {
		std::vector<std::string> dirs{base + "/k" + std::to_string(k)};
		if (k >= 3)
			for (int i = 0; i < 3; i++) dirs.push_back(dirs.back() + "/" + std::string(120, static_cast<char>('a' + i)));
		for (const auto &d : dirs) vn_mkdir(d);
		const std::string dir = dirs.back(), tail = tails[k];
		const std::string f = dir + "/t" + tail + ".shcl", l = dir + "/l" + tail + ".shcl", u = dir + "/u" + tail + ".shcl";
		auto name = [k](std::string p) {
			if (k != 4) return p;
			for (char &c : p) if (c == '/') c = '\\';
			return "\\\\?\\" + p;
		};
		// One line of answers per kind: the changed check, a create-only save over the file, a save through a link, and upgrade by mtime.
		std::string got;
		CHECK(shcl::write_file_atomic(name(f), "a: 1\n") == shcl::WriteStatus::Ok);
		auto doc = shcl::Document::load_file(name(f)).first;
		CHECK(doc.set_int("a", 2) == shcl::SetStatus::Ok);
		CHECK(shcl::write_file_atomic(name(f), "a: 1\nz: 2\n") == shcl::WriteStatus::Ok);
		got += "changed " + std::to_string(static_cast<int>(doc.save_file(name(f))));
		shcl::SaveOptions create;
		create.create = true;
		got += " create-only " + std::to_string(static_cast<int>(doc.save_file_with(name(f), create).first));
		got += shcl::read_file(name(f)).first == "a: 1\nz: 2\n" ? " kept" : " lost";
		CHECK(shcl::write_file_atomic(name(f), "a: 1\n") == shcl::WriteStatus::Ok);
		if (vn_link(l, "t" + tail + ".shcl")) {
			auto ln = shcl::Document::load_file(name(l)).first;
			CHECK(ln.set_int("c", 1) == shcl::SetStatus::Ok);
			got += " link " + std::to_string(static_cast<int>(ln.save_file(name(l)))) + (vn_is_link(l) ? " still a link" : " now a file");
			got += shcl::read_file(name(f)).first.find("c: 1") != std::string::npos ? " edit there" : " edit not there";
		}
		CHECK(shcl::write_file_atomic(name(u), dated) == shcl::WriteStatus::Ok);
		vn_mtime(u, 1790121600); // from 3.0-1f8 on, so the escape is a pin's
		auto up = shcl::upgrade_file(name(u), std::nullopt, false);
		got += up.second ? " upgrade refused" : " upgrade " + up.first.text.substr(0, 30);
		if (!up.first.backup.empty()) vn_remove(up.first.backup);
		if (k == 0) {
			want = got;
			CHECK(want.find("changed " + std::to_string(static_cast<int>(R::Changed)) + " create-only " + std::to_string(static_cast<int>(R::Exists)) + " kept") == 0);
			CHECK(want.find(" link") == std::string::npos || want.find(" link " + std::to_string(static_cast<int>(R::Ok)) + " still a link edit there") != std::string::npos);
			CHECK(want.find("TAB") != std::string::npos);
			CHECK(shcl::upgrade_dated(dated, std::nullopt, std::nullopt, false).current);
		} else if (got != want) {
			std::fprintf(stderr, "veneer FAIL: name kind %d gives \"%s\", the short name \"%s\"\n", k, got.c_str(), want.c_str());
			fails++;
		}
		vn_remove(l);
		vn_remove(f);
		vn_remove(u);
		for (auto d = dirs.rbegin(); d != dirs.rend(); ++d) vn_remove(*d);
	}
#ifdef _WIN32
	// A \\.\ name past MAX_PATH can't take the long form, so every call refuses it and leaves the file and the link alone, where a save replaced the link and skipped the changed check at exit 0 (the C runner's dg0q9, 2026113009064140).
	{
		std::vector<std::string> dirs{base + "/dev"};
		for (int i = 0; i < 3; i++) dirs.push_back(dirs.back() + "/" + std::string(100, static_cast<char>('a' + i)));
		for (const auto &d : dirs) vn_mkdir(d);
		const std::string f = dirs.back() + "/t.shcl", l = dirs.back() + "/l.shcl";
		auto dev = [](std::string p) {
			for (char &c : p) if (c == '/') c = '\\';
			return "\\\\.\\" + p;
		};
		CHECK(shcl::write_file_atomic(f, "a: 1\n") == shcl::WriteStatus::Ok);
		const bool linked = vn_link(l, "t.shcl");
		CHECK(shcl::Document::load_file(dev(f)).second == shcl::FileStatus::Unreadable);
		auto doc = shcl::Document::parse("a: 2\n");
		shcl::SaveOptions how[4];
		how[1].force = true;
		how[2].create = true;
		how[3].create = how[3].force = true;
		for (const auto &o : how) {
			shcl::WriteStatus why = shcl::WriteStatus::Ok;
			CHECK(doc.save_file_with(dev(f), o, &why).first == R::Failed && why == shcl::WriteStatus::Other);
			if (linked) CHECK(doc.save_file_with(dev(l), o).first == R::Failed);
		}
		CHECK(shcl::read_file(f).first == "a: 1\n");
		CHECK(!linked || vn_is_link(l));
		auto up = shcl::upgrade_file(dev(f), std::nullopt, false);
		CHECK(up.second && up.second->kind == shcl::UpgradeErrorKind::Io && up.second->message.find(dev(f)) == 0);
		CHECK(shcl::write_backup(dev(f), "a: 1\n", 0).second.has_value());
		vn_remove(l);
		vn_remove(f);
		for (auto d = dirs.rbegin(); d != dirs.rend(); ++d) vn_remove(*d);
	}
#endif
	vn_remove(base);
	return test_id_end(fails);
}

// The C runner's dg0pc, through the veneer: a file dated before 3.0-9ef with fields beside a `- ` or `*` item under one parent, which that format read and these rules give E001, is refused by upgrade_file with no from, naming the field lines, with the file, its mtime and no backup left as they were (2026113008502166).
static int upgrade_file_refuses_fields_beside_an_item() {
	test_id("dg0pd", "upgrade_file_refuses_fields_beside_an_item");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	const std::string base = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-beside-" + std::to_string((long)getpid());
	vn_mkdir(base);
	const std::string f = base + "/d.shcl";
	for (const char *text : {"x:\n\t- a\n\tc: 1\n\td: 2\n", "x:\n\t* a\n\tc: 1\n\td: 2\n"}) {
		CHECK(shcl::write_file_atomic(f, text) == shcl::WriteStatus::Ok);
		vn_mtime(f, 1787227200); // 2026-08-20 12:00, in 2.0's era
		auto [up, err] = shcl::upgrade_file(f, std::nullopt, false);
		CHECK(err && err->kind == shcl::UpgradeErrorKind::ErrorsLeft && (err->lines == std::vector<std::size_t>{3, 4}));
		CHECK(up.backup.empty());
		CHECK(shcl::read_file(f).first == text);
		CHECK(vn_file_mtime(f) == 1787227200);
		shcl::LoadOptions opts;
		opts.migrate = true;
		const auto loaded = shcl::Document::load_file_opts(f, shcl::Strictness::Standard, opts);
		CHECK(loaded.first.lost_count() == 2);
	}
	vn_remove(f);
	vn_remove(base);
	return test_id_end(fails);
}

// A bare name is the same file as its absolute spelling, whether it was there
// at the load or not, and a file gone since the load is written back
// (2026110312163201, 2026110907535001). The C runner's fixture, in part,
// through the veneer.
static int a_changed_check_knows_its_file_by_any_spelling() {
	test_id("detps", "a_changed_check_knows_its_file_by_any_spelling");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-spelled-" + std::to_string((long)getpid());
	char back[1024];
	using R = shcl::SaveResult;
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
	CHECK(_getcwd(back, sizeof back) && _chdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
	CHECK(getcwd(back, sizeof back) && chdir(dir.c_str()) == 0);
#endif
	auto put_text = [](const std::string &p, const std::string &t) { CHECK(shcl::write_file_atomic(p, t) == shcl::WriteStatus::Ok); };
	auto has = [](const std::string &p, const std::string &t) { return shcl::read_file(p) == std::make_pair(t, shcl::FileStatus::Clean); };
	// A bare name, gone since the load, is written back, since nothing there
	// is no bytes to lose (2026110907535001).
	put_text("i.shcl", "a: 1\n");
	auto gone = shcl::Document::load_file("i.shcl").first;
	std::remove("i.shcl");
	CHECK(gone.save_file(dir + "/i.shcl") == R::Ok && has("i.shcl", "a: 1\n## SHCL format 3.0\n"));
	std::remove("i.shcl");
	// A bare name made where the load found nothing, by any spelling.
	auto [fresh, freshSt] = shcl::Document::load_file("h.shcl");
	CHECK(freshSt == shcl::FileStatus::NotFound);
	CHECK(fresh.set_int("a", 1) == shcl::SetStatus::Ok);
	put_text("h.shcl", "b: 2\n");
	CHECK(fresh.save_file("h.shcl") == R::Changed);
	CHECK(fresh.save_file(dir + "/h.shcl") == R::Changed);
	CHECK(has("h.shcl", "b: 2\n"));
	std::remove("h.shcl");
#ifdef _WIN32
	CHECK(_chdir(back) == 0);
	_rmdir(dir.c_str());
#else
	CHECK(chdir(back) == 0);
	rmdir(dir.c_str());
#endif
	return test_id_end(fails);
}
#endif

#ifndef SHCL_NO_FILE_IO
// A create-only save refuses a file that's there, and a new file takes the
// mode asked for while one already there keeps its own (2026102910482343).
// The C runner's fixture, through the veneer.
static int a_create_only_save_refuses_a_file_already_there() {
	test_id("dekmk", "a_create_only_save_refuses_a_file_already_there");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-create-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	auto has = [](const std::string &p, const std::string &t) { return shcl::read_file(p) == std::make_pair(t, shcl::FileStatus::Clean); };
	shcl::SaveOptions create;
	create.create = true;
	shcl::SaveOptions forced = create;
	forced.force = true;
	const std::string f = dir + "/f.shcl", m = dir + "/m.shcl";
	auto doc = shcl::Document::parse("a: 1\n");
	CHECK(doc.save_file_with(f, create) == std::make_pair(R::Ok, false));
	CHECK(doc.set_int("a", 2) == shcl::SetStatus::Ok);
	shcl::WriteStatus why = shcl::WriteStatus::Other;
	CHECK(doc.save_file_with(f, create, &why).first == R::Exists && why == shcl::WriteStatus::Ok);
	CHECK(doc.save_file_with(f, forced).first == R::Exists);
	CHECK(has(f, "a: 1\n## SHCL format 3.0\n"));
	// A link to nowhere is something at the path, so where it points isn't
	// made (2026110312163207).
	const std::string dangling = dir + "/dangling.shcl", nowhere = dir + "/nowhere.shcl";
#ifdef _WIN32
	// Windows makes a link only with developer mode or the right to, so the
	// row skips there without it (2026110408432594).
	if (!CreateSymbolicLinkA(dangling.c_str(), nowhere.c_str(), 0x2 /* ALLOW_UNPRIVILEGED_CREATE */)) {
		std::printf("veneer smoke: dekmk link row skipped (no symlink)\n");
	} else {
		CHECK(doc.save_file_with(dangling, create).first == R::Exists);
		CHECK(GetFileAttributesA(nowhere.c_str()) == INVALID_FILE_ATTRIBUTES);
		std::remove(dangling.c_str());
	}
#else
	struct stat ns;
	CHECK(symlink(nowhere.c_str(), dangling.c_str()) == 0);
	CHECK(doc.save_file_with(dangling, create).first == R::Exists);
	CHECK(lstat(nowhere.c_str(), &ns) != 0);
	std::remove(dangling.c_str());
	shcl::SaveOptions mode = create;
	mode.mode = 0604;
	CHECK(doc.save_file_with(m, mode).first == R::Ok);
	struct stat ms;
	CHECK(stat(m.c_str(), &ms) == 0 && (ms.st_mode & 07777) == 0604);
	// A file already there keeps its own.
	mode.create = false;
	mode.mode = 0600;
	CHECK(doc.save_file_with(m, mode).first == R::Ok);
	CHECK(stat(m.c_str(), &ms) == 0 && (ms.st_mode & 07777) == 0604);
#endif
	std::remove(f.c_str());
	std::remove(m.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// What after_create_check makes at the path: this text, or with plant_link a link to it. Null makes nothing.
static const char *plant_text;
#ifndef _WIN32
static const char *plant_link;
#endif
static void after_create_check(const char *path) {
	if (plant_text) {
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		std::FILE *f = std::fopen(path, "wb");
		CHECK(f != nullptr);
		if (f) {
			std::fputs(plant_text, f);
			std::fclose(f);
		}
	}
#ifndef _WIN32
	if (plant_link) CHECK(symlink(plant_link, path) == 0);
#endif
}

// The C runner's create race rows, through the veneer: another save makes the file right after this one's create check, so this one meets it at the changed check, or with force at the write's own check. Every row is Exists, with the winner's file left as it was (2026113010332686).
static int a_create_only_save_that_loses_the_race_is_told_the_file_is_there() {
	test_id("dg0qw", "a_create_only_save_that_loses_the_race_is_told_the_file_is_there");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-create-race-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	auto has = [](const std::string &p, const std::string &t) { return shcl::read_file(p) == std::make_pair(t, shcl::FileStatus::Clean); };
	shcl::SaveOptions create;
	create.create = true;
	shcl::SaveOptions forced = create;
	forced.force = true;
	shcl::SaveOptions kept = create;
	kept.keep_lines = kept.lossy = true;
	std::vector<std::string> made;
	// Bytes this document never saw: the changed check is where it meets them.
	for (const auto &row : {std::make_pair("plain", create), std::make_pair("forced", forced), std::make_pair("kept", kept)}) {
		const std::string p = dir + "/" + row.first + ".shcl";
		auto doc = shcl::Document::parse_keep_lines("a: 1\n", shcl::Strictness::Standard);
		plant_text = "b: 2\n";
		CHECK(doc.save_file_with(p, row.second).first == R::Exists);
		CHECK(has(p, "b: 2\n"));
		made.push_back(p);
	}
	// The bytes this document loaded, from a file removed since: the changed check passes, and the write's own check meets them.
	const std::string seen = dir + "/seen.shcl";
	plant_text = nullptr;
	CHECK(shcl::write_file_atomic(seen, "a: 1\n") == shcl::WriteStatus::Ok);
	auto loaded = shcl::Document::load_file(seen).first;
	CHECK(std::remove(seen.c_str()) == 0);
	plant_text = "a: 1\n";
	CHECK(loaded.save_file_with(seen, create).first == R::Exists);
	CHECK(has(seen, "a: 1\n"));
	made.push_back(seen);
	plant_text = nullptr;
	auto doc = shcl::Document::parse("a: 1\n");
#ifndef _WIN32
	// A link to nowhere is something at the path too.
	const std::string dangling = dir + "/dangling.shcl", nowhere = dir + "/nowhere.shcl";
	struct stat ns;
	plant_link = nowhere.c_str();
	CHECK(doc.save_file_with(dangling, create).first == R::Exists);
	CHECK(lstat(nowhere.c_str(), &ns) != 0);
	plant_link = nullptr;
	made.push_back(dangling);
#endif
	// The control: with nothing made, the same save writes.
	const std::string alone = dir + "/alone.shcl";
	CHECK(doc.save_file_with(alone, create).first == R::Ok);
	made.push_back(alone);
	for (const auto &p : made) std::remove(p.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// The C runner's rows through the veneer: a save whose changed check found no file leaves the one another save makes right after it, and is Changed (2026122118092602).
static int a_save_that_found_no_file_does_not_replace_one() {
	test_id("dgynk", "a_save_that_found_no_file_does_not_replace_one");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	const std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-found-none-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	const std::string p = dir + "/f.shcl", alone = dir + "/alone.shcl";
	auto doc = shcl::Document::parse("a: 1\n");
	plant_text = "b: 2\n";
	CHECK(doc.save_file_with(p, shcl::SaveOptions()).first == R::Changed);
	CHECK(shcl::read_file(p) == std::make_pair(std::string("b: 2\n"), shcl::FileStatus::Clean));
	plant_text = nullptr;
	CHECK(doc.save_file_with(alone, shcl::SaveOptions()).first == R::Ok);
	std::remove(p.c_str());
	std::remove(alone.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}
#endif

// A NUL in the name is kept, with the tag where Rust, Go and Python put it, rather than the name cut short at the NUL (2026112811591850). The names are Python's for the pinned clock.
static int a_backup_name_keeps_a_nul() {
	test_id("dfz1k", "a_backup_name_keeps_a_nul");
	using namespace std::string_literals;
	const std::string tag = "_backup_20261004-001500_format-v2";
	CHECK(shcl::backup_file_name("/x/c.shcl\0x"s, 2) == "/x/c"s + tag + ".shcl\0x"s);
	CHECK(shcl::backup_file_name("/x/c\0d.shcl"s, 2) == "/x/c\0d"s + tag + ".shcl");
	CHECK(shcl::backup_file_name("/x/c\0x"s, 2) == "/x/c\0x"s + tag);
	CHECK(shcl::backup_file_name("\0/c.shcl"s, 2) == "\0/c"s + tag + ".shcl");
	CHECK(shcl::backup_file_name("/x/.\0"s, 2) == "/x/.\0"s + tag);
	CHECK(shcl::backup_file_name("/x/a.b\0.c"s, 2) == "/x/a.b\0"s + tag + ".c");
	CHECK(shcl::backup_file_name("/x/a\x01.c", 2) == "/x/a\x01" + tag + ".c");
	CHECK(shcl::backup_file_name("c.shcl", 2) == "c" + tag + ".shcl");
	return test_id_end(fails);
}

// The line-keeping text call refuses a document from a newer format, as its
// save does, so a program that writes the text itself can't write a newer
// format's lines back by these rules. A current one gives its text
// (2026111708542868). The C runner's fixture, through the veneer.
static int a_newer_format_document_gives_no_text() {
	test_id("dffw2", "a_newer_format_document_gives_no_text");
	using R = shcl::SaveResult;
	const auto refused = std::make_tuple(R::TooNew, std::string(), false);
	for (const char *text : {"a: 1\n##    Format   4\n", "a: 1\n## SHCL format 3.1\n", "a: 1\n## SHCL format 4.0\n"}) {
		auto d = shcl::Document::parse_keep_lines(text, shcl::Strictness::Standard);
		CHECK(d.newer_format());
		CHECK(d.to_text_keep_lines() == refused);
		CHECK(d.set_int("a", 2) == shcl::SetStatus::Ok);
		CHECK(d.to_text_keep_lines() == refused);
		// Without the kept text too, where it would give the canonical form.
		CHECK(shcl::Document::parse(text).to_text_keep_lines() == refused);
	}
	// A merge takes a newer layer's reading, and the text call with it.
	auto m = shcl::Document::parse_keep_lines("a: 1\n", shcl::Strictness::Standard);
	m.merge(shcl::Document::parse("b: 2\n##    Format   4\n"));
	CHECK(m.to_text_keep_lines() == refused);
	// This format, an older one and none give their text.
	for (const char *text : {"a: 1\n## SHCL format 3.0\n", "a: 1\n##    Format   3\n", "a: 1\n##    Format   2\n", "a: 1\n"}) {
		auto d = shcl::Document::parse_keep_lines(text, shcl::Strictness::Standard);
		CHECK(std::get<0>(d.to_text_keep_lines()) == R::Ok);
	}
	return test_id_end(fails);
}

#ifndef SHCL_NO_FILE_IO
// A document from a newer format reads and edits as usual, and every save of
// it is refused with nothing written, whatever the options. The same reading
// as H006 decides, and a merge takes a newer layer's (2026102910482344). The C
// runner's fixture, through the veneer.
static int a_newer_format_document_saves_nowhere() {
	test_id("dekvy", "a_newer_format_document_saves_nowhere");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-newer-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	const std::string newer = "a: 1\n\n##    Format   4\n";
	const std::string f = dir + "/f.shcl", other = dir + "/other.shcl";
	CHECK(shcl::write_file_atomic(f, newer) == shcl::WriteStatus::Ok);
	auto loaded = shcl::Document::load_file(f);
	auto &doc = loaded.first;
	CHECK(doc.newer_format());
	bool hint = false;
	for (const auto &d : doc.diagnostics()) hint = hint || d.code == "H006";
	CHECK(hint);
	CHECK(doc.read_int("a").value == 1);
	CHECK(doc.set_int("a", 2) == shcl::SetStatus::Ok);
	CHECK(doc.read_int("a").value == 2);
	shcl::WriteStatus why = shcl::WriteStatus::Other;
	CHECK(doc.save_file(f, &why) == R::TooNew && why == shcl::WriteStatus::Ok);
	CHECK(doc.save_file_lossy(f) == R::TooNew);
	CHECK(doc.save_file_keep_lines(f) == std::make_pair(R::TooNew, false));
	shcl::SaveOptions all;
	all.lossy = all.keep_lines = all.force = all.create = all.banner = true;
	all.mode = 0600;
	CHECK(doc.save_file_with(f, all).first == R::TooNew);
	CHECK(shcl::read_file(f) == std::make_pair(newer, shcl::FileStatus::Clean));
	CHECK(doc.save_file(other) == R::TooNew);
	CHECK(shcl::read_file(other).second == shcl::FileStatus::NotFound);
	auto parsed = shcl::Document::parse(newer);
	CHECK(parsed.newer_format() && parsed.save_file(other) == R::TooNew);
	auto current = shcl::Document::parse("a: 1\n##    Format   3\n");
	CHECK(!current.newer_format() && current.save_file(other) == R::Ok);
	auto base = shcl::Document::parse("b: 2\n");
	base.merge(parsed);
	CHECK(base.newer_format() && base.save_file(other) == R::TooNew);
	std::remove(f.c_str());
	std::remove(other.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A save of a document loaded from a file found to be an older format, one the
// upgrade without from would convert, is OldFormat and old_format_line names
// the line, as to_text_keep_lines is, whatever the options. After a load with
// migrate, only a line the upgrade with the same from names refuses. A file
// the upgrade leaves, or only restamps, saves, and so does a parse
// (2026120215010501). The C runner's rows, through the veneer.
static int a_save_of_an_older_format_file_refuses_and_names_the_line() {
	test_id("dg4h6", "a_save_of_an_older_format_file_refuses_and_names_the_line");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-oldsave-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	const std::int64_t v20 = 1787227200, a37 = 1791201600, e9ef = 1792497600, a65 = 1793534400, dec1 = 1796126400;
	const std::string idx = "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n";
	struct Row { std::string text; std::int64_t mtime; int load; std::size_t line; };
	const Row rows[] = {
		// The rows stamped 2.0 or with a pin are out: such a stamp is ignored since 2026120908123388.
		// {"## SHCL format 2.0\na: x, y\nb: 1\n", dec1, 0, 2},
		// {"## SHCL format 2.0\na: x, y\nb: 1\n", dec1, 1, 2},
		{"a: x, y\nb: 1\n", v20, 0, 1},
		// {"## SHCL format 3.0-a37\na: x, y\nb: 1\n", dec1, 1, 2},
		// {"## SHCL format 2.0\np: a,b\nq: x, y\n", dec1, 0, 2},
		// {"##    Format   2\nb: 1\na: x, y\n", dec1, 1, 3},
		{"b: 1\na: \"x\\ty\"\n", a37, 0, 2},
		{idx, e9ef, 0, 3},
		{idx, e9ef, 2, 3},
		{idx, e9ef, 3, 3},
		{idx, a65, 1, 0},
		// {"## SHCL format 2.0\np: a\nb: 1\n", dec1, 1, 0},
		{"p: a\nb: 1\n", v20, 0, 0},
		{"a: x, y\nb: 1\n## SHCL format 3.0\n", v20, 1, 0},
		{"a: x, y\nb: 1\n", dec1, 0, 0},
		{"##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n", dec1, 0, 0},
		{"##    Format   3\nsrv:\n\t- web\nsrv(0).tls: on\nb: 1\n", e9ef, 1, 4},
		{"a: x, y\nb: 1\n", v20, 2, 0},
		{"a: x, y\nb: 1\n", v20, 3, 0},
		// {"## SHCL format 2.0\np: a,b\nb: 1\n", dec1, 3, 0},
	};
	const std::string f = dir + "/f.shcl";
	for (const Row &r : rows) {
		if (r.load < 2) CHECK(shcl::unconverted_line(r.text, r.mtime).value_or(0) == r.line);
		CHECK(shcl::write_file_atomic(f, r.text) == shcl::WriteStatus::Ok);
		vn_mtime(f, r.mtime);
		shcl::LoadOptions opts;
		opts.keep_lines = r.load == 1 || r.load == 3;
		opts.migrate = r.load >= 2;
		auto loaded = shcl::Document::load_file_opts(f, shcl::Strictness::Standard, opts);
		auto &doc = loaded.first;
		CHECK(doc.set_int("b", 2) == shcl::SetStatus::Ok);
		CHECK(doc.old_format_line() == r.line);
		if (!r.line) {
			CHECK(std::get<0>(doc.to_text_keep_lines()) == R::Ok);
			CHECK(doc.save_file_keep_lines(f).first == R::Ok);
			continue;
		}
		CHECK(doc.to_text_keep_lines() == std::make_tuple(R::OldFormat, std::string(), false));
		CHECK(doc.save_file(f) == R::OldFormat);
		CHECK(doc.save_file_keep_lines(f) == std::make_pair(R::OldFormat, false));
		shcl::SaveOptions all;
		all.lossy = all.keep_lines = all.force = all.banner = true;
		CHECK(doc.save_file_with(f, all).first == R::OldFormat);
		CHECK(shcl::read_file(f) == std::make_pair(r.text, shcl::FileStatus::Clean));
		auto parsed = shcl::Document::parse_keep_lines(r.text, shcl::Strictness::Loose);
		CHECK(parsed.old_format_line() == 0 && std::get<0>(parsed.to_text_keep_lines()) == R::Ok);
	}
	// The upgrade the result names converts it, and the save then goes. Dated, since a 2.0 stamp is ignored (2026120908123388).
	CHECK(shcl::write_file_atomic(f, "a: x, y\nb: 1\n") == shcl::WriteStatus::Ok);
	vn_mtime(f, v20);
	CHECK(!shcl::upgrade_file(f, std::nullopt, false).second);
	auto up = shcl::Document::load_file_keep_lines(f, shcl::Strictness::Standard);
	CHECK(up.first.set_int("b", 2) == shcl::SetStatus::Ok);
	CHECK(up.first.save_file_keep_lines(f) == std::make_pair(R::Ok, true));
	CHECK(shcl::read_file(f).first == "a: [x, y]\nb: 2\n## SHCL format 3.0\n");
	std::remove(f.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A merged document has its layers' lines, so a save of it is OldFormat as the
// save of a layer found to be an older format is, and old_format_line names
// that layer's line. So is to_text_keep_lines, a parse merged with such a
// layer, and a merge of the merged document. The document's own line comes
// first. A layer loaded with migrate saves as before unless its upgrade still names a line, and one this format reads saves as
// before (2026121611320932). The C runner's rows, through the veneer.
static int a_merge_of_an_older_format_layer_refuses_its_save() {
	test_id("dgq7e", "a_merge_of_an_older_format_layer_refuses_its_save");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-mergeold-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	const std::int64_t v20 = 1787227200, dec1 = 1796126400;
	const std::string base = "z: 1\n## SHCL format 3.0\n", old = "a: x, y\nq: 2\n";
	struct Row { std::string btext; std::int64_t bmtime; std::string otext; std::int64_t omtime; bool migrate; std::size_t line, lline; };
	const Row rows[] = {
		{base, dec1, old, v20, false, 1, 1},
		{base, dec1, "q: 2\na: x, y\n", v20, false, 2, 2},
		{"b: 1\na: x, y\n", v20, old, v20, false, 2, 1},
		{base, dec1, old, v20, true, 0, 0},
		{base, dec1, old, dec1, false, 0, 0},
		{base, dec1, "srv:\n\t- web\nsrv(0).tls: on\nb: 1\n", 1792497600, true, 3, 3},
	};
	const std::string f = dir + "/base.shcl", g = dir + "/over.shcl", fresh = dir + "/fresh.shcl";
	for (const Row &r : rows) {
		CHECK(shcl::write_file_atomic(f, r.btext) == shcl::WriteStatus::Ok);
		vn_mtime(f, r.bmtime);
		CHECK(shcl::write_file_atomic(g, r.otext) == shcl::WriteStatus::Ok);
		vn_mtime(g, r.omtime);
		std::remove(fresh.c_str());
		shcl::LoadOptions opts;
		opts.migrate = r.migrate;
		auto loaded = shcl::Document::load_file(f);
		auto &doc = loaded.first;
		auto over = shcl::Document::load_file_opts(g, shcl::Strictness::Standard, opts);
		doc.merge(over.first);
		auto parsed = shcl::Document::parse("");
		parsed.merge(over.first);
		auto twice = shcl::Document::parse("");
		twice.merge(doc);
		CHECK(doc.old_format_line() == r.line);
		CHECK(parsed.old_format_line() == r.lline);
		CHECK(twice.old_format_line() == r.line);
		if (!r.line) {
			CHECK(std::get<0>(doc.to_text_keep_lines()) == R::Ok);
			CHECK(doc.save_file(f) == R::Ok);
			CHECK(parsed.save_file(fresh) == R::Ok);
			continue;
		}
		CHECK(doc.to_text_keep_lines() == std::make_tuple(R::OldFormat, std::string(), false));
		CHECK(doc.save_file(f) == R::OldFormat);
		CHECK(shcl::read_file(f) == std::make_pair(r.btext, shcl::FileStatus::Clean));
		CHECK(parsed.save_file(fresh) == R::OldFormat);
		CHECK(twice.save_file(fresh) == R::OldFormat);
		CHECK(shcl::read_file(fresh).second == shcl::FileStatus::NotFound);
	}
	std::remove(f.c_str());
	std::remove(g.c_str());
	std::remove(fresh.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A load with migrate and a from before this major, of a file whose stamp names
// this major and that loads with an error, gives E031 on each line the upgrade
// with the same from rewrites, and its save is OldFormat naming the first,
// whatever the options. A clean one gets none (2026120116172612). The C
// runner's rows, through the veneer.
static int a_migrate_load_from_older_of_a_major_3_stamp_names_the_lines_and_its_save_refuses() {
	test_id("dg5c4", "a_migrate_load_from_older_of_a_major_3_stamp_names_the_lines_and_its_save_refuses");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-stamp3from-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	struct Row { std::string text; std::string from; std::vector<std::size_t> lines; };
	const Row rows[] = {
		{"p: a, b\n## SHCL format 3.0\n", "2.0", {1}},
		{"p: a, b\n##    Format   3\n", "2.0", {1}},
		// A pin's or 2.0's stamp is ignored since 2026120908123388, so the rows holding one are out.
		// {"p: a, b\n## SHCL format 3.0-a37\n", "1.1", {1}},
		// {"## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n", "2.0", {2, 3}},
		{"## SHCL format 3.0\np: a,b\nk[x].n: 1\n", "2.0", {2, 3}},
		// {"## SHCL format 3.0-a37\np: a,b\nk[x].n: 1\n", "2.0", {2, 3}},
		{"##    Format   3\np: a,b\nk[x].n: 1\n", "1.1", {2, 3}},
		// {"## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n", "1.1", {2, 3}},
		{"## SHCL format 3.0\np: a,b\nq: 1\n", "2.0", {}},
		// {"## SHCL format 3.0-9ef\np: a,b\n", "1.1", {}},
		// {"## SHCL format 2.0\np: a,b\nk[x].n: 1\n", "1.1", {}},
		{"p: a, b\n## SHCL format 3.0\n", "3.0", {}},
	};
	const std::string f = dir + "/m.shcl";
	for (const Row &r : rows) {
		for (bool keep : {false, true}) {
			CHECK(shcl::write_file_atomic(f, r.text) == shcl::WriteStatus::Ok);
			shcl::LoadOptions opts;
			opts.keep_lines = keep;
			opts.migrate = true;
			opts.from = r.from;
			auto loaded = shcl::Document::load_file_opts(f, shcl::Strictness::Standard, opts);
			auto &doc = loaded.first;
			std::vector<std::size_t> named;
			for (const auto &d : doc.diagnostics())
				if (d.code == "E031" && d.severity == shcl::Severity::Error) named.push_back(d.line);
			CHECK(named == r.lines);
			if (r.lines.empty()) {
				CHECK(doc.old_format_line() == 0);
				shcl::SaveOptions go;
				go.keep_lines = keep;
				go.force = go.lossy = true;
				CHECK(doc.save_file_with(f, go).first == R::Ok);
				continue;
			}
			CHECK(loaded.second == shcl::FileStatus::HadErrors && doc.lost_count() >= r.lines.size());
			CHECK(doc.old_format_line() == r.lines[0]);
			CHECK(doc.to_text_keep_lines() == std::make_tuple(R::OldFormat, std::string(), false));
			CHECK(doc.save_file(f) == R::OldFormat);
			CHECK(doc.save_file_keep_lines(f) == std::make_pair(R::OldFormat, false));
			shcl::SaveOptions all;
			all.lossy = all.keep_lines = all.force = all.banner = true;
			CHECK(doc.save_file_with(f, all).first == R::OldFormat);
			CHECK(shcl::read_file(f) == std::make_pair(r.text, shcl::FileStatus::Clean));
		}
	}
	// The upgrade the refusal names settles it, and the load reads the list the upgrade wrote.
	CHECK(shcl::write_file_atomic(f, "## SHCL format 3.0-9ef\np: a,b\nk[x].n: 1\n") == shcl::WriteStatus::Ok);
	CHECK(!shcl::upgrade_file(f, "2.0", false).second);
	shcl::LoadOptions mo;
	mo.migrate = true;
	mo.from = "2.0";
	auto after = shcl::Document::load_file_opts(f, shcl::Strictness::Standard, mo);
	CHECK(after.second == shcl::FileStatus::Clean);
	CHECK(after.first.read_string_array("p").value == std::vector<std::string>({"a", "b"}));
	CHECK(after.first.save_file(f) == R::Ok);
	std::remove(f.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A raw body line that starts like a Format line or stamp is a value no save
// rewrites, so where the conversion changes it, unconverted_line names it and
// the save is OldFormat. After a load with migrate and a from before this
// major, of a file stamped this major, it gets E031 and the save is OldFormat.
// Only the line read_format_version finds is skipped as the stamp
// (2026120415341996). The C runner's rows, through the veneer.
static int a_raw_body_line_like_a_format_line_that_the_conversion_changes_refuses_the_save() {
	test_id("dg6mn", "a_raw_body_line_like_a_format_line_that_the_conversion_changes_refuses_the_save");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-rawstamp-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	const std::int64_t nov20 = 1795176000; // 2026-11-20 12:00
	struct Row { std::string text; std::int64_t mtime; std::string from; std::size_t line; };
	const Row rows[] = {
		// A plain load's rows were stamped 2.0, which is ignored since 2026120908123388, so at a recent mtime nothing is older.
		// {"## SHCL format 2.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
		// {"## SHCL format 2.0\nr: ~~~\n\t## SHCL format 2.0 is the old one\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
		// {"## SHCL format 2.0\nr: ~~~\n\t# Format 2\n~~~\n\t~~~\nx: 1\n", nov20, "", 3},
		{"## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "2.0", 3},
		{"## SHCL format 3.0\nr: ~~~\n\t##    Format   2\n~~~\n\t~~~\nx: 1\n", nov20, "1.0", 3},
	};
	const std::string f = dir + "/m.shcl";
	for (const Row &r : rows) {
		CHECK(shcl::write_file_atomic(f, r.text) == shcl::WriteStatus::Ok);
		vn_mtime(f, r.mtime);
		shcl::LoadOptions opts;
		opts.migrate = !r.from.empty();
		if (opts.migrate) opts.from = r.from;
		auto loaded = shcl::Document::load_file_opts(f, shcl::Strictness::Standard, opts);
		auto &doc = loaded.first;
		if (!opts.migrate) {
			CHECK(shcl::unconverted_line(r.text, r.mtime).value_or(0) == r.line);
		} else {
			std::size_t first = 0;
			for (const auto &d : doc.diagnostics())
				if (d.code == "E031" && !first) first = d.line;
			CHECK(first == r.line);
		}
		CHECK(doc.old_format_line() == r.line);
		CHECK(doc.save_file(f) == shcl::SaveResult::OldFormat);
		CHECK(shcl::read_file(f) == std::make_pair(r.text, shcl::FileStatus::Clean));
	}
	std::remove(f.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A load with migrate and a pin's from, of a clean file stamped this format
// whole, reads it as it is, since the upgrade with the same from leaves such a
// file, and its save and a second such load read the same. One that loads with
// an error, or a pin's stamp, both convert (2026120321351036). The C runner's
// rows, through the veneer. A pin's from names one format, so the upgrade
// needs no mtime.
static int a_migrate_load_with_a_pins_from_of_a_clean_file_stamped_3_0_reads_it_as_the_upgrade_leaves_it() {
	test_id("dg685", "a_migrate_load_with_a_pins_from_of_a_clean_file_stamped_3_0_reads_it_as_the_upgrade_leaves_it");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-pinfrom-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	struct Row { std::string text; std::string from; std::string path; bool left; };
	const Row rows[] = {
		{"## SHCL format 3.0\np: a,b\n", "3.0-a37", "p", true},
		{"## SHCL format 3.0\np: a,b\n", "3.0-f8e", "p", true},
		{"d: \"C:\\\\ok\"\n## SHCL format 3.0\n", "3.0-1f8", "d", true},
		{"t: \"a\\tb\"\n## SHCL format 3.0\n", "3.0-a37", "t", true},
		{"## SHCL format 3.0\np: a,b\nq: x, y\n", "3.0-a37", "p", false},
		{"## SHCL format 3.0-a37\np: a,b\n", "3.0-a37", "p", false},
	};
	const std::string f = dir + "/m.shcl";
	for (const Row &r : rows) {
		for (bool keep : {false, true}) {
			CHECK(shcl::write_file_atomic(f, r.text) == shcl::WriteStatus::Ok);
			const auto up = shcl::upgrade_dated(r.text, std::nullopt, r.from, false);
			CHECK(up.current == r.left);
			const std::string want = shcl::Document::parse(up.text).read_string(r.path).value;
			if (r.left) CHECK(want == shcl::Document::parse(r.text).read_string(r.path).value);
			shcl::LoadOptions opts;
			opts.keep_lines = keep;
			opts.migrate = true;
			opts.from = r.from;
			auto loaded = shcl::Document::load_file_opts(f, shcl::Strictness::Standard, opts);
			CHECK(loaded.second == shcl::FileStatus::Clean);
			CHECK(loaded.first.read_string(r.path).value == want);
			shcl::SaveOptions go;
			go.keep_lines = keep;
			CHECK(loaded.first.save_file_with(f, go).first == shcl::SaveResult::Ok);
			CHECK(shcl::Document::load_file(f).first.read_string(r.path).value == want);
			CHECK(shcl::Document::load_file_opts(f, shcl::Strictness::Standard, opts).first.read_string(r.path).value == want);
		}
	}
	std::remove(f.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A pin's from leaves a file whose stamp names a newer format as it is, in migrate and in a load with migrate, as the upgrade with that from does, so the load reads as a plain load, H006 included (2026120414400080, 2026120414123149). The C runner's rows, through the veneer.
static int a_pins_from_leaves_a_file_stamped_newer_as_it_is() {
	test_id("dg6kh", "a_pins_from_leaves_a_file_stamped_newer_as_it_is");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-newerpin-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	struct Row { std::string text; std::string from; std::string path; };
	const std::string body = "x: a, b\nt: \"a\\tb\"\n";
	const Row rows[] = {
		{body + "## SHCL format 4.0\n", "3.0-1f8", "x"},
		{body + "## SHCL format 4.0\n", "3.0-a37", "t"},
		{body + "## SHCL format 3.1\n", "3", "x"},
		{body + "##    Format   4\n", "3.0-30d", "t"},
		{"## SHCL format 4\nx: a, b\n", "3.0-a37", "x"},
		{"## SHCL format 3.1\nx: a,b\n", "3.0-f8e", "x"},
		{"## SHCL format 3.0\np: a,b\n## SHCL format 4.0\n", "3.0-b10", "p"},
		{"##    Format   4\np: a,b\n", "3.0-a37", "p"},
	};
	const auto diags = [](const shcl::Document &d) {
		std::string out;
		for (const auto &x : d.diagnostics()) out += std::to_string(x.line) + " " + x.code + "; ";
		return out;
	};
	const std::string f = dir + "/n.shcl";
	for (const Row &r : rows) {
		for (const auto &m : {shcl::migrate(r.text, r.from), shcl::migrate_unstamped(r.text, r.from)}) {
			CHECK(m.current);
			CHECK(m.text == r.text);
		}
		CHECK(shcl::upgrade_dated(r.text, std::nullopt, r.from, false).current);
		CHECK(shcl::write_file_atomic(f, r.text) == shcl::WriteStatus::Ok);
		const auto plain = shcl::Document::load_file(f);
		CHECK(diags(plain.first).find(" H006;") != std::string::npos);
		const auto want = plain.first.read_string(r.path);
		for (bool keep : {false, true}) {
			shcl::LoadOptions opts;
			opts.keep_lines = keep;
			opts.migrate = true;
			opts.from = r.from;
			const auto loaded = shcl::Document::load_file_opts(f, shcl::Strictness::Standard, opts);
			CHECK(loaded.second == plain.second);
			CHECK(diags(loaded.first) == diags(plain.first));
			const auto got = loaded.first.read_string(r.path);
			CHECK(got.value == want.value);
			CHECK(got.status == want.status);
		}
	}
	std::remove(f.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A save adds the info block only when its options ask, and the document keeps
// it, so the next save writes it too. Without, the file gets only the stamp
// (2026111016205705). The C runner's fixture, through the veneer.
static int a_save_can_add_the_info_block() {
	test_id("dffwy", "a_save_can_add_the_info_block");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-banner-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	const std::string f = dir + "/f.shcl";
	const std::string banner_text(shcl::GEN_BANNER), stamp_head(shcl::STAMP_HEAD);
	auto text = [&f]() { return shcl::read_file(f).first; };
	auto shaped = [&](const std::string &t, const std::string &head) {
		return t.compare(0, head.size(), head) == 0 && t.size() >= banner_text.size() && t.compare(t.size() - banner_text.size(), std::string::npos, banner_text) == 0 && t.find(stamp_head) == std::string::npos;
	};
	shcl::SaveOptions force;
	force.force = true;
	shcl::SaveOptions banner = force;
	banner.banner = true;
	auto w = shcl::Document::parse("a: 1\n");
	w.set_banner(true);
	const std::string want = w.to_canonical();
	CHECK(shaped(want, "a: 1\n"));
	// Off, the file gets the stamp and no block.
	auto doc = shcl::Document::parse("a: 1\n");
	CHECK(doc.save_file_with(f, force) == std::make_pair(R::Ok, false));
	CHECK(text() == "a: 1\n" + std::string(shcl::STAMP_LINE) + "\n");
	// On, it ends with the block, and the document keeps it. Asked again, the
	// block already there stays the one block.
	for (const auto &o : {banner, force, banner}) {
		CHECK(doc.save_file_with(f, o) == std::make_pair(R::Ok, false));
		CHECK(text() == want);
	}
	// Keeping lines, the file's own lines stay as they were.
	const std::string own = "# note\na:   1\n";
	CHECK(shcl::write_file_atomic(f, own) == shcl::WriteStatus::Ok);
	auto kept = shcl::Document::load_file_keep_lines(f, shcl::Strictness::Standard).first;
	shcl::SaveOptions keep;
	keep.keep_lines = keep.banner = true;
	CHECK(kept.save_file_with(f, keep) == std::make_pair(R::Ok, true));
	CHECK(shaped(text(), own));
	CHECK(shcl::Document::load_file_keep_lines(f, shcl::Strictness::Standard).first.to_canonical() == kept.to_canonical());
	// A newer format's document is refused first, and gets no block.
	auto newer = shcl::Document::parse("a: 1\n##    Format   4\n");
	const std::string before = newer.to_canonical();
	CHECK(newer.save_file_with(f, banner).first == R::TooNew);
	CHECK(newer.to_canonical() == before);
	std::remove(f.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// Without the info block, upgrade ends the text with the stamp, and the next
// run finds it current (2026111814503025). The C runner's fixture, through the
// veneer.
static int upgrade_can_leave_the_info_block_off() {
	test_id("dffxe", "upgrade_can_leave_the_info_block_off");
	const auto up = shcl::upgrade("p: a,b\n", "2.0", false);
	CHECK(!up.current && up.text == "p: [a, b]\n" + std::string(shcl::STAMP_LINE) + "\n");
	CHECK(shcl::upgrade(up.text, std::nullopt, false).current && shcl::upgrade(up.text, "2.0", false).current);
	CHECK(shcl::upgrade("p: a,b\n", "2.0", true).text.find("## This config file format is SHCL.") != std::string::npos);
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-nobanner-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	const std::string f = dir + "/f.shcl";
	CHECK(shcl::write_file_atomic(f, "p: a,b\n") == shcl::WriteStatus::Ok);
	auto [fu, err] = shcl::upgrade_file(f, "2.0", false);
	CHECK(!err && shcl::read_file(f).first == up.text && shcl::read_file(fu.backup).first == "p: a,b\n");
	std::remove(f.c_str());
	std::remove(fu.backup.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A load that migrates in memory writes nothing, and its save gets every
// check a plain load's does, over the file it read (2026111708542849).
static int a_load_that_migrates_saves_through_the_guards() {
	test_id("dfe4v", "a_load_that_migrates_saves_through_the_guards");
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-loadmig-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	using F = shcl::FileStatus;
	const auto std_ = shcl::Strictness::Standard;
	const std::string f = dir + "/f.shcl", gone = dir + "/gone.shcl";
	const std::string old = "p: a,b\n# kept\nq: 1\n";
	shcl::LoadOptions opts;
	opts.keep_lines = opts.migrate = true;
	opts.from = "2.0";
	const std::string migrated = shcl::migrate_unstamped(old, "2.0").text;
	CHECK(migrated != old);
	// The document is the migrated text's, and the load writes nothing.
	CHECK(shcl::write_file_atomic(f, old) == shcl::WriteStatus::Ok);
	{
		auto loaded = shcl::Document::load_file_opts(f, std_, opts);
		auto &doc = loaded.first;
		CHECK(loaded.second == F::Clean);
		CHECK(doc.to_text_keep_lines() == std::make_tuple(shcl::SaveResult::Ok, migrated + std::string(shcl::STAMP_LINE) + "\n", true));
		CHECK(shcl::read_file(f).first == old);
		// A save over the file it read is no change, and keeps its lines.
		CHECK(doc.set_int("q", 2) == shcl::SetStatus::Ok);
		CHECK(doc.save_file_keep_lines(f) == std::make_pair(R::Ok, true));
		CHECK(shcl::read_file(f).first == "p: [a, b]\n# kept\nq: 2\n## SHCL format 3.0\n");
	}
	// Another program's edit since the load is refused.
	CHECK(shcl::write_file_atomic(f, old) == shcl::WriteStatus::Ok);
	{
		auto loaded = shcl::Document::load_file_opts(f, std_, opts);
		CHECK(shcl::write_file_atomic(f, "p: x\n") == shcl::WriteStatus::Ok);
		CHECK(loaded.first.save_file_keep_lines(f).first == R::Changed);
		CHECK(shcl::read_file(f).first == "p: x\n");
	}
	// A newer format's file is parsed as it is, and refuses every save.
	const std::string newer = "a: 1\n\n##    Format   4\n";
	CHECK(shcl::write_file_atomic(f, newer) == shcl::WriteStatus::Ok);
	{
		auto loaded = shcl::Document::load_file_opts(f, std_, opts);
		CHECK(loaded.first.newer_format());
		CHECK(loaded.first.save_file_keep_lines(f).first == R::TooNew);
		CHECK(shcl::read_file(f).first == newer);
	}
	// What the migration counts lost is lost to a canonical save.
	const std::string lossy = "k: [x, y]\n";
	CHECK(shcl::migrate_unstamped(lossy, "2.0").lost > 0);
	CHECK(shcl::write_file_atomic(f, lossy) == shcl::WriteStatus::Ok);
	{
		shcl::LoadOptions canon = opts;
		canon.keep_lines = false;
		auto loaded = shcl::Document::load_file_opts(f, std_, canon);
		CHECK(loaded.first.save_file(f) == R::Refused);
		CHECK(shcl::read_file(f).first == lossy);
	}
	// Without migrate it is load_file, and with it a missing file is too.
	CHECK(shcl::write_file_atomic(f, old) == shcl::WriteStatus::Ok);
	{
		auto plain = shcl::Document::load_file_opts(f, std_, shcl::LoadOptions{});
		auto want = shcl::Document::load_file(f);
		CHECK(plain.second == want.second && plain.first.to_canonical() == want.first.to_canonical());
		CHECK(shcl::Document::load_file_opts(gone, std_, opts).second == F::NotFound);
	}
	std::remove(f.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}

// A path holding a NUL is refused, as Rust, Go and Python refuse it, rather
// than cut short at the NUL into another file's name (2026110312163208).
static int a_path_holding_a_nul_is_refused() {
	test_id("devwa", "a_path_holding_a_nul_is_refused");
	using namespace std::string_literals;
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-nul-" + std::to_string((long)getpid());
#ifdef _WIN32
	CHECK(_mkdir(dir.c_str()) == 0);
#else
	CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
	using R = shcl::SaveResult;
	using W = shcl::WriteStatus;
	using F = shcl::FileStatus;
	const std::string real = dir + "/real.shcl", cut = real + "\0evil"s;
	auto doc = shcl::Document::parse("a: 1\n");
	W why = W::Ok;
	CHECK(doc.save_file(cut, &why) == R::Failed && why == W::Other);
	CHECK(doc.save_file_lossy(cut) == R::Failed);
	CHECK(doc.save_file_keep_lines(cut) == std::make_pair(R::Failed, false));
	why = W::Ok;
	CHECK(doc.save_file_with(cut, shcl::SaveOptions{}, &why) == std::make_pair(R::Failed, false) && why == W::Other);
	CHECK(shcl::write_file_atomic(cut, "a: 1\n") == W::Other);
	CHECK(shcl::read_file(real).second == F::NotFound);
	// Nor is the file before the NUL read, or kept and replaced.
	CHECK(shcl::write_file_atomic(real, "b: 2\n") == W::Ok);
	CHECK(shcl::read_file(cut) == std::make_pair(std::string(), F::Unreadable));
	for (const auto &loaded : {shcl::Document::load_file(cut), shcl::Document::load_file_with(cut, shcl::Strictness::Strict),
		     shcl::Document::load_file_keep_lines(cut, shcl::Strictness::Standard),
		     shcl::Document::load_file_opts(cut, shcl::Strictness::Standard, shcl::LoadOptions{true, true, "2.0"})}) {
		CHECK(loaded.second == F::Unreadable && loaded.first.read_int("b").status == shcl::Status::NotFound);
	}
	auto up = shcl::upgrade_file(cut, "2.0", true).second;
	CHECK(up && up->kind == shcl::UpgradeErrorKind::Io && up->status == W::Other);
	auto kept = shcl::write_backup(cut, "b: 2\n", 2).second;
	CHECK(kept && kept->kind == shcl::UpgradeErrorKind::Io && kept->status == W::Other);
	CHECK(shcl::read_file(real) == std::make_pair(std::string("b: 2\n"), F::Clean));
	// A config path with a NUL in its folder doesn't start a Schema line's
	// relative path in the folder before the NUL. One in the name is no part
	// of where it starts.
	const std::string line = "##    Schema   real.shcl\n";
	auto in = shcl::read_named_schema(line, dir + "\0x/c.shcl"s);
	CHECK(in.status == shcl::SchemaStatus::Unreadable && in.text.empty() && in.line == 1 && in.path == dir + "\0x/real.shcl"s);
	CHECK(shcl::read_named_schema("##    Schema   /nowhere.shcl\n", dir + "\0x/c.shcl"s).status == shcl::SchemaStatus::FileNotFound);
	auto named = shcl::read_named_schema(line, dir + "/c.shcl\0x"s);
	CHECK(named.status == shcl::SchemaStatus::Good && named.text == "b: 2\n");
	std::remove(real.c_str());
	rmdir(dir.c_str());
	return test_id_end(fails);
}
#endif

// Registered before the first call that takes a lock, so it runs after whatever that call made with a destructor is gone, as the destructor of a static config object does. The locks were such a thing, and libc++'s abort when used after it, so a save made there was lost (2026122120270729). libstdc++'s have none, so only a libc++ build can fail this.
static void used_while_the_program_exits() {
	test_id("dgyqe", "a_document_works_while_the_program_exits");
	fails = 0;
	auto d = shcl::Document::parse("runs: 1\n");
	const auto schema = shcl::Document::parse("field: runs\n\ttype: int\n");
	CHECK(d.get_or<std::int64_t>("runs", 0) == 1 && d.validate(schema).empty());
	CHECK(d.set_int("runs", 2) == shcl::SetStatus::Ok && d.to_canonical().rfind("runs: 2\n", 0) == 0);
#ifndef SHCL_NO_FILE_IO
	const char *tmp = std::getenv("TMPDIR");
	if (!tmp || !*tmp) tmp = std::getenv("TEMP");
	if (!tmp || !*tmp) tmp = std::getenv("TMP");
	const std::string f = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-exit-" + std::to_string(static_cast<long>(getpid())) + ".shcl";
	CHECK(d.save_file(f) == shcl::SaveResult::Ok);
	auto [back, how] = shcl::Document::load_file(f);
	CHECK(how == shcl::FileStatus::Clean && back.get_or<std::int64_t>("runs", 0) == 2);
	std::remove(f.c_str());
#endif
	if (test_id_end(fails)) std::_Exit(1);
}

int main() {
	const int late = std::atexit(used_while_the_program_exits);
	test_id("d9v59", "veneer_smoke");
	// The clock every runner pins, as conformance.c does.
#ifdef _WIN32
	_putenv_s("SHCL_TEST_CLOCK", "2026-10-04 00:15:00 -420 PDT");
#else
	setenv("SHCL_TEST_CLOCK", "2026-10-04 00:15:00 -420 PDT", 1);
#endif
	using S = shcl::SetStatus;
	const std::string src =
		"name: demo\n"
		"port: 8080\n"
		"ratio: 3.5\n"
		"on: yes\n"
		"tags: [red, green, blue]\n"
		"city: Chicago\n"
		"city: Boston\n";

	auto doc = shcl::Document::parse(src);
	// False only when the parse could not allocate, so every accessor below
	// is asking about a document that exists.
	CHECK(static_cast<bool>(doc));

	auto port = doc.get<int64_t>("port");
	CHECK(port.ok() && port.status == shcl::Status::Good && port.value == 8080);

	auto ratio = doc.read_float("ratio");
	CHECK(ratio.ok() && ratio.value == 3.5);

	auto name = doc.get<std::string>("name");
	CHECK(name.value == "demo");

	// yes is a Standard boolean.
	auto on = doc.read_bool("on");
	CHECK(on.ok() && on.value == true);

	auto tags = doc.read_string_array("tags");
	CHECK(tags.ok() && tags.value.size() == 3 && tags.value[1] == "green");

	// Two same-name leaves are instances, not one scalar.
	CHECK(doc.count("city") == 2);

	CHECK(shcl::quote_segment("port") == "port");
	CHECK(shcl::quote_segment("q n") == "\"q n\"");
	// A default view has no buffer, and quotes as "" does (2026112811591806).
	CHECK(shcl::quote_segment(std::string_view{}) == "\"\"" && shcl::quote_segment("") == "\"\"");
	auto cities = doc.instances("city");
	CHECK(cities.size() == 2 && cities[0] == "Chicago" && cities[1] == "Boston");

	CHECK(doc.line("port") == 2 && doc.line("nope") == 0);
	auto cityLines = doc.lines("city");
	CHECK(cityLines.size() == 2 && cityLines[0] == 6 && cityLines[1] == 7);
	CHECK(doc.lines("nope").empty());
	auto kids = doc.children("");
	CHECK(kids.size() == 7 && kids[0] == "name" && kids[5] == "city" && kids[6] == "city");
	CHECK(doc.children("nope").empty());
	CHECK(doc.check_set_path("port") == S::Ok);
	CHECK(doc.check_set_path("city(*)") == S::Wildcard);
	auto multi = doc.read_string("city");
	CHECK(multi.status == shcl::Status::Multiple);

	// Loose strictness widens coercions.
	auto loose = shcl::Document::parse_with("pct: 50%\n", shcl::Strictness::Loose);
	auto pct = loose.read_float("pct");
	CHECK(pct.ok() && pct.value == 0.5);

	// Canonical form is stable and re-parseable.
	std::string canon = doc.to_canonical();
	auto again = shcl::Document::parse(canon);
	CHECK(again.to_canonical() == canon);

	auto missing = doc.read_int("nope");
	CHECK(missing.status == shcl::Status::NotFound);
	// A path that cannot parse is BadPath, last in the order, and the
	// fallback still covers it.
	CHECK(doc.read_int("city[Boston]").status == shcl::Status::BadPath);
	CHECK(doc.get<std::string>("port: 1").status == shcl::Status::BadPath);
	CHECK(doc.read_int_array("a..b").status == shcl::Status::BadPath && doc.read_int_array("a..b").slots.empty());
	CHECK(doc.get_or<int64_t>("city[Boston]", 9) == 9 && doc.count("city[Boston]") == 0);
	CHECK(std::string(shcl::to_string(shcl::Status::BadPath)) == "BadPath" && shcl::status_code(shcl::Status::BadPath) == 1);
	CHECK(shcl::Status::BadPath > shcl::Status::Multiple);
	// The list reads' status twins, on the fixture the runners use.
	{
		auto ld = shcl::Document::parse("site: a\n\tport: 1\nsite: b\n");
		auto lc = ld.read_count("site");
		CHECK(lc.value == 2 && lc.status == shcl::Status::Good && lc.slots.empty());
		CHECK(ld.read_count("site(*).port").value == 2 && ld.read_count("site(*).port").status == shcl::Status::Good);
		CHECK(ld.read_count("nope").status == shcl::Status::NotFound && ld.read_count("nope(*)").status == shcl::Status::NotFound);
		CHECK(ld.read_count("site[0]").value == 0 && ld.read_count("site[0]").status == shcl::Status::BadPath);
		auto li = ld.read_instances("site(*).port");
		CHECK(li.status == shcl::Status::Good && li.value == std::vector<std::string>({"1", ""}));
		CHECK(ld.read_instances("nope").status == shcl::Status::NotFound);
		CHECK(ld.read_instances("site..port").status == shcl::Status::BadPath && ld.read_instances("site..port").value.empty());
		auto lk = ld.read_children("site(0)");
		CHECK(lk.status == shcl::Status::Good && lk.value == std::vector<std::string>({"port"}));
		CHECK(ld.read_children("site(1)").status == shcl::Status::Good && ld.read_children("site(1)").value.empty());
		CHECK(ld.read_children("nope").status == shcl::Status::NotFound);
		CHECK(ld.read_children("h:p").status == shcl::Status::BadPath);
		CHECK(ld.read_children("").status == shcl::Status::Good && ld.read_children("").value.size() == 2);
	}
	// The other path calls' status twins, on the fixture the runners use.
	{
		auto pd = shcl::Document::parse("# about site\nsite: a\n\tport: 1\nsite: b\nName: x\n");
		auto pl = pd.read_line("site(0)");
		CHECK(pl.value == 2 && pl.status == shcl::Status::Good && pl.slots.empty());
		CHECK(pd.read_line("site").status == shcl::Status::Multiple && pd.read_line("nope").status == shcl::Status::NotFound);
		CHECK(pd.read_line("site..port").value == 0 && pd.read_line("site..port").status == shcl::Status::BadPath);
		auto pa = pd.read_authored_name("name");
		CHECK(pa.value == "Name" && pa.status == shcl::Status::Good);
		CHECK(pd.read_authored_name("site").status == shcl::Status::Multiple && pd.read_authored_name("h:p").status == shcl::Status::BadPath);
		auto pls = pd.read_lines("site(*).port");
		CHECK(pls.status == shcl::Status::Good && pls.value == std::vector<std::size_t>({3, 0}));
		CHECK(pd.read_lines("nope").status == shcl::Status::NotFound && pd.read_lines("site[0]").status == shcl::Status::BadPath);
		auto pc = pd.read_comments("site");
		CHECK(pc.status == shcl::Status::Good && pc.value == std::vector<std::string>({"# about site"}));
		CHECK(pd.read_comments("site(1)").status == shcl::Status::Good && pd.read_comments("site(1)").value.empty());
		CHECK(pd.read_comments("site(*).nope").status == shcl::Status::NotFound && pd.read_comments("").status == shcl::Status::BadPath);
		CHECK(pd.read_exists("site(*).port").value && pd.read_exists("site(*).port").status == shcl::Status::Good);
		CHECK(!pd.read_exists("nope").value && pd.read_exists("nope").status == shcl::Status::NotFound);
		CHECK(!pd.read_exists("user name").value && pd.read_exists("user name").status == shcl::Status::BadPath);
		CHECK(pd.try_clear_comments("site.port: 1").status == shcl::Status::BadPath && pd.try_remove("site(.port").status == shcl::Status::BadPath);
		CHECK(pd.try_clear_comments("nope").status == shcl::Status::NotFound && pd.try_remove("nope").status == shcl::Status::NotFound);
		auto pr = pd.try_clear_comments("site");
		CHECK(pr.value == 1 && pr.status == shcl::Status::Good);
		pr = pd.try_remove("site");
		CHECK(pr.value == 2 && pr.status == shcl::Status::Good);
	}

	// Convenience tier: value on Good, call-site fallback otherwise.
	CHECK(doc.get_or<int64_t>("port", 9) == 8080);
	CHECK(doc.get_or<int64_t>("nope", 9) == 9);
	CHECK(doc.get_or<std::string>("nope", std::string("fb")) == "fb");

	// The rest of the read surface the veneer used to be missing: the quoted
	// flag, existence, per-slot array statuses, and the datetime array.
	auto qd = shcl::Document::parse("a: @null\nb: \"@null\"\nnums: [1, x, 3]\nwhen: [2026-08-02, nope]\nc: `#FF8800`\n");
	CHECK(!qd.quoted("a") && qd.quoted("b") && !qd.quoted("nope"));
	CHECK(qd.quoted("c") && qd.backtick("c") && !qd.backtick("b") && qd.read_string("c").value == "#FF8800");
	CHECK(qd.raw("b") == "\"@null\"" && qd.raw("c") == "`#FF8800`" && qd.raw("nums") == "[1, x, 3]" && qd.raw("nope").empty());
	CHECK(qd.read_raw_text("b").value == "\"@null\"" && qd.read_raw_text("nope").status == shcl::Status::NotFound);
	CHECK(qd.exists("a") && !qd.exists("nope"));
	auto nums = qd.read_int_array("nums");
	CHECK(nums.slots.size() == 3 && nums.slots[0] == shcl::Status::Good && nums.slots[1] == shcl::Status::BadType);
	CHECK(qd.read_int("a").slots.empty()); // scalar reads have no slots
	auto when = qd.read_datetime_array_str("when");
	CHECK(when.value.size() == 2 && when.value[0] == "2026-08-02" && when.slots[1] == shcl::Status::BadType);
	auto whenDt = qd.read_datetime_array("when");
	CHECK(whenDt.value.size() == 2 && whenDt.value[0].str() == "2026-08-02" && whenDt.slots[1] == shcl::Status::BadType);
	CHECK(std::string(shcl::to_string(shcl::Status::BadType)) == "BadType");
	CHECK(shcl::status_code(shcl::Status::Good) == 0 && shcl::status_code(shcl::Status::Multiple) == 5);
	CHECK(shcl::strictness_from_arg("STRICT") == shcl::Strictness::Strict && shcl::strictness_from_arg("1") == shcl::Strictness::Loose);
	CHECK(!shcl::strictness_from_arg("4") && !shcl::strictness_from_arg(""));
	CHECK(shcl::format_float(0.1) == "0.1" && shcl::format_float(-2.5) == "-2.5");
	// A value as set_string writes it, through the core.
	{
		CHECK(shcl::format_value("1,200") == "1,200" && shcl::format_value("a b") == "\"a b\"");
		CHECK(!shcl::format_value("a\xff" "b"));
		auto fw = shcl::Document::parse("");
		CHECK(fw.set_string("k", "x\ty") == shcl::SetStatus::Ok && fw.to_canonical() == "k: " + *shcl::format_value("x\ty") + "\n" + std::string(shcl::STAMP_LINE) + "\n");
		// Over a quoted value too, or Loose reads it as a number (2026101514324702).
		auto fq = shcl::Document::parse_with("k: \"x\"\n", shcl::Strictness::Loose);
		CHECK(fq.set_string("k", "1,200") == shcl::SetStatus::Ok && !fq.quoted("k") && fq.read_int("k").status == shcl::Status::BadType);
		CHECK(fq.to_canonical() == "k: " + *shcl::format_value("1,200") + "\n" + std::string(shcl::STAMP_LINE) + "\n");
	}
	// An array as set_string_array writes it, through the core.
	{
		CHECK(shcl::format_array({"80", "a b", "1,200"}) == "[80, \"a b\", \"1,200\"]" && shcl::format_array({}) == "[]");
		CHECK(!shcl::format_array({"x", "a\xff" "b"}));
		auto fa = shcl::Document::parse("");
		CHECK(fa.set_string_array("k", {"x\ty", ""}) == shcl::SetStatus::Ok && fa.to_canonical() == "k: " + *shcl::format_array({"x\ty", ""}) + "\n" + std::string(shcl::STAMP_LINE) + "\n");
	}
	// The CLI's stderr line, through the core.
	{
		auto fdoc = shcl::Document::parse("a: 1\nb: [x\n");
		auto fd = fdoc.diagnostics().at(0);
		CHECK(!fd.message.empty() && shcl::format_diagnostic(fd) == "line 2: Error: E019 " + fd.message);
		CHECK(shcl::format_diagnostic({4, shcl::Severity::Hint, "", "H001"}) == "line 4: Hint: H001");
		CHECK(shcl::format_diagnostic({3, shcl::Severity::Error, "x y", "V091"}) == "schema line 3: Error: V091 x y");
		CHECK(shcl::format_diagnostic({0, shcl::Severity::Error, "z", "V099"}) == "line 0: Error: V099 z");
		CHECK(shcl::format_diagnostic({1, shcl::Severity::Error, std::string("a\0b", 3), "E001"}) == std::string("line 1: Error: E001 a\0b", 23));
		CHECK(std::string(shcl::to_string(shcl::Severity::Error)) == "Error" && std::string(shcl::to_string(shcl::Severity::Hint)) == "Hint");
	}
	CHECK(shcl::parse_datetime("2026-07-12T09:30Z")->str() == "2026-07-12T09:30Z");
	// The fields are the reference's: what was written, and nothing else.
	{
		auto dt = *shcl::parse_datetime("2026-07-12T09:30:05.250-05:30");
		const shcl::Date day{2026, 7, 12};
		const shcl::Time at{9, 30, 5u};
		CHECK(dt.date == day && dt.time == at && dt.frac == std::string("250"));
		CHECK(dt.zone && dt.zone->kind == shcl::ZoneKind::Offset && dt.zone->offset_minutes == -330);
		auto clock = *shcl::parse_datetime("09:30");
		CHECK(!clock.date && clock.time && !clock.time->second && !clock.frac && !clock.zone);
		const shcl::Zone utc{shcl::ZoneKind::Utc, 0};
		CHECK(shcl::parse_datetime("2026-07-12T09:30Z")->zone == utc);
		shcl::DateTime built;
		built.date = shcl::Date{2026, 1, 2};
		built.time = shcl::Time{3, 4, std::nullopt};
		CHECK(built.str() == "2026-01-02T03:04" && built == *shcl::parse_datetime("2026-01-02T03:04"));
		CHECK(built != *shcl::parse_datetime("2026-01-02T03:04Z"));
	}
	// The format constants are the C macros, so there is one copy of each.
	CHECK(shcl::MAX_DEPTH == 512 && shcl::FORMAT_MAJOR == 3 && shcl::FORMAT_LINE == "##    Format   3.0");
	CHECK(shcl::FORMAT_LINE.substr(0, shcl::FORMAT_LINE_HEAD.size()) == shcl::FORMAT_LINE_HEAD);
	CHECK(shcl::GEN_BANNER.find(shcl::FORMAT_LINE) != std::string_view::npos && shcl::MIGRATED_LINE == "##    Migrated from SHCL 2.x.");
	CHECK(!shcl::parse_datetime("notadate") && !shcl::parse_datetime(""));

	// The rest of the surface, item by item: strictness, strict_failed, paths,
	// authored_name, the raw pair, the float/bool arrays, and the typed get
	// over double and bool.
	CHECK(doc.strictness() == shcl::Strictness::Standard);
	CHECK(!doc.strict_failed());
	auto strictDoc = shcl::Document::parse_with("x 1\n", shcl::Strictness::Strict);
	CHECK(strictDoc.strict_failed());
	// parse_limited: a capped load stops with E020, the parsed part readable.
	auto capped = shcl::Document::parse_limited("a: 1\nb: 2\nc: 3\nd: 4\n", shcl::Strictness::Standard, 2, 0, 0);
	CHECK(capped.error_count() == 1 && capped.get_or<std::int64_t>("a", 0) == 1 && !capped.exists("d"));
	auto elCapped = shcl::Document::parse_limited("arr: 1, 2, 3\n", shcl::Strictness::Standard, 0, 2, 0);
	CHECK(elCapped.error_count() == 1 && !elCapped.exists("arr"));
	auto allPaths = doc.paths();
	CHECK(allPaths.size() == 6 && allPaths[0] == "name" && allPaths[5] == "city");
	// A repeated key: every instance's children, and a path per instance.
	auto acct = shcl::Document::parse("account: w\n\temail: e@x\n\t\tsshkey: k1\n\temail: f@x\n\t\tsshkey: k2\n");
	CHECK(acct.children("account.email").size() == 2);
	auto each = acct.instance_paths();
	CHECK(each.size() == 5 && each[1] == "account.email(0)" && each[4] == "account.email(1).sshkey");
	auto acctFields = acct.fields();
	CHECK(acctFields.size() == 5 && acctFields[4].path == each[4] && acctFields[4].name == "sshkey" && acctFields[4].value == "k2" && acctFields[4].line == 5);
	auto emails = acct.read_fields("account.email");
	CHECK(emails.status == shcl::Status::Good && emails.value.size() == 2 && emails.value[1] == acctFields[3]);
	CHECK(acct.read_fields("account(*).nope").status == shcl::Status::Good && acct.read_fields("account(*).nope").value[0] == shcl::Field{});
	auto keys = acct.read_child_fields("account.email");
	CHECK(keys.status == shcl::Status::Good && keys.value.size() == 2 && keys.value[0] == acctFields[2]);
	CHECK(acct.read_child_fields("h:p").status == shcl::Status::BadPath);
	auto spelled = shcl::Document::parse("SYMBOLS: 3\n");
	CHECK(spelled.authored_name("symbols") == "SYMBOLS");
	CHECK(spelled.authored_name("missing").empty());
	auto rawDoc = shcl::Document::parse("blk:\n\t```sql\n\tselect 1\n\t```\n");
	auto rb = rawDoc.read_raw("blk");
	CHECK(rb.ok() && rb.value == "select 1");
	CHECK(rawDoc.read_raw_info("blk").value == "sql");
	CHECK(rawDoc.read_raw("missing").status == shcl::Status::NotFound);
	auto fa = qd.read_float_array("nums");
	CHECK(fa.slots.size() == 3 && fa.slots[1] == shcl::Status::BadType && fa.value[2] == 3.0);
	auto ba = shcl::Document::parse("flags: [true, false, x]\n").read_bool_array("flags");
	CHECK(ba.value.size() == 3 && ba.value[0] && !ba.value[1] && ba.slots[2] == shcl::Status::BadType);
	CHECK(doc.get<double>("ratio").value == 3.5);
	CHECK(doc.get<bool>("on").value == true);
	CHECK(doc.get_or<double>("ratio", 0.0) == 3.5);
	CHECK(doc.get_or<double>("nope", 1.25) == 1.25);
	CHECK(doc.get_or<bool>("on", false) == true);
	CHECK(doc.get_or<bool>("nope", true) == true);
	// The rest of the convenience tier, which C leaves out because its reads
	// borrow memory and the veneer's copy it.
	CHECK(doc.get_or<std::vector<std::string>>("tags", {}) == std::vector<std::string>({"red", "green", "blue"}));
	CHECK(doc.get_or<std::vector<int64_t>>("tags", {7}) == std::vector<int64_t>({7}));
	CHECK(qd.get_or<std::vector<double>>("nums", {}).empty()); // a bad slot is not Good
	CHECK(doc.get_or<std::vector<bool>>("nope", {true}) == std::vector<bool>({true}));
	auto oneDay = shcl::Document::parse("d: 2026-08-02\nds: [2026-08-02, 2026-08-03]\n");
	auto fallbackDay = oneDay.read_datetime("d").value;
	CHECK(oneDay.get_or<shcl::DateTime>("d", shcl::DateTime()).str() == "2026-08-02");
	CHECK(oneDay.get_or<shcl::DateTime>("nope", fallbackDay).str() == "2026-08-02");
	auto days = oneDay.get_or<std::vector<shcl::DateTime>>("ds", {});
	CHECK(days.size() == 2 && days[1].str() == "2026-08-03");
	CHECK(rawDoc.get_raw_or("blk", "") == "select 1" && rawDoc.get_raw_info_or("blk", "") == "sql");
	CHECK(rawDoc.get_raw_or("missing", "fb") == "fb" && rawDoc.get_raw_info_or("missing", "fb") == "fb");

	// Schema validation rides through the veneer: a conforming doc is clean, a
	// violation has its stable V-code, and a key-level schema fault still
	// lets the unknown-field sweep run (the faulted entry keeps its path).
	// `city` is written twice, so it needs its repeat (V008).
	auto schema = shcl::Document::parse("field: port\n\ttype: int\n\tmin: 1\nfield: city\n\trepeat: [1, 2]\nfield: ratio\nfield: name\nfield: on\nfield: tags\n");
	CHECK(doc.validate(schema).empty());
	auto badschema = shcl::Document::parse("field: port\n\ttype: int\n\tmin: 90000\n");
	auto vd = doc.validate(badschema);
	CHECK(vd.size() >= 1 && vd[0].code == "V005");
	auto broken = shcl::Document::parse("field: port\n\tfrobnicate: 1\n");
	auto fd = doc.validate(broken);
	CHECK(fd.size() >= 2 && fd[0].code == "V090" && fd.back().code == "V001");
	// A schema that does not load is a lone V099 through every entry point,
	// and a failed generate leaves no fault behind that reads as one.
	auto noload = shcl::Document::parse("field: port\n\ttype: int\n\tmax: \"65535\n");
	auto nv = shcl::Document::parse("port: 99999\n").validate(noload);
	CHECK(nv.size() == 1 && nv[0].code == "V099" && nv[0].line == 0);
	auto [ntext, nfaults] = shcl::generate(noload, true);
	CHECK(ntext.empty() && nfaults.size() == 1 && nfaults[0].code == "V099");
	CHECK(shcl::generate(broken, true).second.size() >= 1);
	auto fdAgain = doc.validate(broken);
	CHECK(fdAgain.size() == fd.size() && fdAgain[0].code == "V090");

	// Layered loading: overlay a higher-priority doc; leaf override, container merge.
	auto base = shcl::Document::parse("port: 8080\nserver: web1\n\tport: 80\n");
	auto over = shcl::Document::parse("port: 9090\nserver: web1\n\thost: h1\n");
	base.merge(over);
	CHECK(base.get_or<int64_t>("port", 0) == 9090);
	CHECK(base.get_or<int64_t>("server(web1).port", 0) == 80);
	CHECK(base.get_or<std::string>("server(web1).host", std::string()) == "h1");
	// Merged onto itself, a document is left as it is (20260918b item 19).
	{
		auto self = shcl::Document::parse("# c\na: 1\nbad line\n");
		auto before = self.to_canonical();
		self.merge(self);
		CHECK(self.to_canonical() == before);
	}
	// Compaction: the same document in fresh storage.
	auto beforeCompact = base.to_canonical();
	base.compact();
	CHECK(base.to_canonical() == beforeCompact && base.get_or<int64_t>("port", 0) == 9090);

	// Schema-driven generation: a starter config with a required live field.
	// The default run appends the format footer; --no-banner is the same bytes
	// without it.
	auto gschema = shcl::Document::parse("field: port\n\ttype: int\n\trequired: yes\n\tdefault: 8080\n");
	// The 2.x rewrite comes back as an owned string: the selector sugar loses
	// its colon and a comma list goes in brackets.
	// Told the file is 2.x, the list is rewritten and the result is stamped
	// with the format line, which is what makes a second run a no-op.
	auto mig = shcl::migrate("base:[Boston]\n\tlat: 42\nnote: a,b\n", "2.0");
	CHECK(mig.text == "base: Boston\n\tlat: 42\nnote: [a, b]\n##    Format   3.0\n##    Migrated from SHCL 2.x.\n");
	CHECK(!mig.current && mig.ambiguous == 0 && mig.lost == 0);
	CHECK(shcl::migrate(mig.text, "2.0").current);
	// Not told, and the file does not say: `a,b` reads as an array under 2.x
	// and one string here, so it is left as written and counted rather than
	// guessed at.
	auto amb = shcl::migrate("note: a,b\n", std::nullopt);
	CHECK(amb.ambiguous == 1 && amb.text == "note: a,b\n");
	// Without the stamp, for a program that writes the info block itself; the
	// Format line is what format_version reads.
	auto unst = shcl::migrate_unstamped("base:[Boston]\n\tlat: 42\nnote: a,b\n", "2.0");
	CHECK(unst.text == "base: Boston\n\tlat: 42\nnote: [a, b]\n" && !unst.current);
	CHECK(shcl::format_version(mig.text) == 3u && !shcl::format_version(unst.text));
	// The status forms tell an unstamped file from a damaged line, and the
	// load hints at a stamp naming another major.
	auto fv = shcl::read_format_version("a: 1\n##    Format   3x\n");
	CHECK(fv.status == shcl::Status::BadType && fv.value == 0u);
	CHECK(shcl::read_format_version("a: 1\n").status == shcl::Status::NotFound);
	CHECK(shcl::read_format_version("##    Format\n").status == shcl::Status::Empty);
	fv = shcl::read_format_version(mig.text);
	CHECK(fv.status == shcl::Status::Good && fv.value == 3u);
	// The stamp a save writes and the format names read as their major.
	CHECK(shcl::STAMP_LINE == "## SHCL format 3.0" && shcl::FORMAT_MINOR == 0u);
	CHECK(shcl::FORMAT_NAMES.back()[0] == "3.0" && shcl::FORMAT_NAMES[4][0] == "3.0-871" && shcl::FORMAT_NAMES[4][1] == "3.0-1f8");
	// A pin's or an older format's stamp is ignored, and gets no hint (2026120908123388).
	CHECK(shcl::format_version(std::string(shcl::STAMP_LINE) + "\n") == 3u && !shcl::format_version("## SHCL format 3.0-a37\n"));
	auto older = shcl::Document::parse("a: 1\n##    Format   2\n");
	CHECK(older.diagnostics().empty());
	auto sr = shcl::read_schema_ref("##    Schema   ./s.shcl\n");
	CHECK(sr.status == shcl::Status::Good && sr.value == "./s.shcl");
	CHECK(shcl::read_schema_ref("##    Schema\n").status == shcl::Status::Empty);
	CHECK(shcl::read_schema_ref("a: 1\n").status == shcl::Status::NotFound && !shcl::schema_ref("##    Schema\n"));
	// upgrade makes over text that does not load clean, with the info block,
	// and leaves the result alone the next time.
	auto up = shcl::upgrade("tags: a, b\n", std::nullopt, true);
	CHECK(!up.current && up.format == 2u && up.lost == 0 && up.backup.empty());
	CHECK(up.text == "tags: [a, b]\n\n" + std::string(shcl::GEN_BANNER));
	CHECK(up.diagnostics.size() == 1 && up.diagnostics[0].code == "E026");
	CHECK(shcl::upgrade(up.text, std::nullopt, true).current && shcl::upgrade(up.text, std::nullopt, true).diagnostics.empty());
	// 2026-09-01 leaves 2.0 the newest format. Without it, a text with no
	// tells reads as this format, which keeps its errors (2026111908444554).
	CHECK(shcl::upgrade_dated("a: x,y\nb: \"q\n", 1788220800, std::nullopt, true).ambiguous == 1);
	// With from_v2, a fresh text that would keep an error is not made.
	auto left = shcl::upgrade("a: 1\nb 2\n##    Format   3\n", "2.0", true);
	CHECK(!left.current && left.errors_left == std::vector<std::size_t>{2} && left.text == "a: 1\nb 2\n##    Format   3\n");
	// Durations and sizes: the name's unit, the caller's, and base 10.
	{
		shcl::Document ds = shcl::Document::parse("timeout-ms: 1.5s\nwait: 90\ncache-mb: 2\nraw: 64\n");
		CHECK(ds.read_duration("timeout-ms").value == std::chrono::milliseconds(1500));
		CHECK(ds.read_duration("wait").status == shcl::Status::BadType);
		CHECK(ds.read_duration("wait", shcl::DurationUnit::Seconds).value == std::chrono::milliseconds(90000));
		CHECK(ds.get_duration_or("nope", std::nullopt, std::chrono::milliseconds(7)) == std::chrono::milliseconds(7));
		CHECK(ds.read_size("cache-mb").value == int64_t{2} * 1024 * 1024);
		CHECK(ds.read_size("cache-mb", std::nullopt, true).value == 2000000);
		CHECK(ds.get_size_or("raw", shcl::SizeUnit::Kibi, false, 0) == 65536);
		CHECK(shcl::duration_unit_from_spelling("h") == shcl::DurationUnit::Hours && !shcl::duration_unit_from_spelling("H"));
		CHECK(shcl::size_unit_from_spelling("kB") == shcl::SizeUnit::Kilo && !shcl::size_unit_from_spelling("Mb"));
		CHECK(shcl::spelling(shcl::SizeUnit::Gibi) == "GiB" && shcl::spelling(shcl::DurationUnit::Millis) == "ms");
	}
	// The Schema line, first one wins; one in a raw body is content.
	CHECK(shcl::schema_ref("x: 1\n##    Schema   ./a.shcl  \n##    Schema   b\n") == std::optional<std::string>("./a.shcl"));
	CHECK(!shcl::schema_ref("r:\n\t```\n##    Schema   a\n\t```\n"));
	CHECK(std::string(shcl::SCHEMA_LINE_HEAD) + "x" == "##    Schema   x");
	auto [bare, bareFaults] = shcl::generate(gschema, true);
	CHECK(bareFaults.empty() && bare == "## int, required\nport: 8080\n");
	auto [starter, starterFaults] = shcl::generate(gschema);
	CHECK(starterFaults.empty() && starter.rfind(bare, 0) == 0);
	CHECK(starter.find("This config file format is SHCL.", bare.size()) != std::string::npos);
	auto faulty = shcl::generate(shcl::Document::parse("field: port\n\tfrobnicate: 1\n"));
	CHECK(faulty.first.empty() && !faulty.second.empty() && faulty.second[0].code == "V090");
	// Generation-only codes come back from the call, the way the reference
	// returns them, and each call's list is its own. The schema keeps only its
	// own diagnostics, E014 here.
	auto genfault = shcl::Document::parse("field: p\n\ttype: int\n\trequired: yes\n\tmin: 1\n\tmax: 10\n\tdefault: 99\nbad line\n");
	for (int i = 0; i < 3; i++) {
		auto [gtext, gfaults] = shcl::generate(genfault, true);
		// The E014 means the schema did not load, and generate answers that
		// with a lone V099 since 2026100717500004, so V097 is never reached.
		// CHECK(gtext.empty() && gfaults.size() == 1 && gfaults[0].code == "V097" && gfaults[0].severity == shcl::Severity::Error);
		CHECK(gtext.empty() && gfaults.size() == 1 && gfaults[0].code == "V099" && gfaults[0].severity == shcl::Severity::Error);
	}
	auto genfaultLoads = shcl::Document::parse("field: p\n\ttype: int\n\trequired: yes\n\tmin: 1\n\tmax: 10\n\tdefault: 99\n");
	for (int i = 0; i < 3; i++) {
		auto [gtext, gfaults] = shcl::generate(genfaultLoads, true);
		CHECK(gtext.empty() && gfaults.size() == 1 && gfaults[0].code == "V097" && gfaults[0].severity == shcl::Severity::Error);
	}
	CHECK(genfaultLoads.diagnostics().empty());
	auto ownDiags = genfault.diagnostics();
	CHECK(ownDiags.size() == 1 && ownDiags[0].code == "E014");
	// A default-constructed Document is an empty one, not a null handle.
	shcl::Document blank;
	CHECK(blank.to_canonical() == std::string(shcl::STAMP_LINE) + "\n" && blank.count("x") == 0 && blank.diagnostics().empty());

	// One-shot: one combined list (parse then validation), error predicate.
	auto combined = shcl::Document::load_and_validate(": nope\nport: x\n", "field: port\n\ttype: int\n", shcl::Strictness::Standard);
	auto cdiags = combined.diagnostics();
	CHECK(cdiags.size() == 2 && cdiags[0].code == "E014" && cdiags[1].code == "V003");
	CHECK(cdiags[0].severity == shcl::Severity::Error && cdiags[0].line == 1);
	auto hinted = shcl::Document::parse("a: 1\na: 2\n").diagnostics();
	CHECK(hinted.size() == 1 && hinted[0].code == "H001" && hinted[0].severity == shcl::Severity::Hint);
	CHECK(combined.error_count() == 2);
	CHECK(combined.get_or<std::string>("port", std::string()) == "x"); // doc still usable
	auto clean = shcl::Document::load_and_validate("a: 1\n", "", shcl::Strictness::Standard);
	CHECK(clean.error_count() == 0 && clean.diagnostics().empty());
	// The parsed-schema form: the same list as the text form, from one schema
	// document reused, and the same strict answer on a validation error alone.
	{
		auto vschema = shcl::Document::parse("field: port\n\ttype: int\n");
		for (int round = 0; round < 2; round++) {
			auto viaDoc = shcl::Document::load_and_validate_with(": nope\nport: x\n", vschema, shcl::Strictness::Standard).diagnostics();
			CHECK(viaDoc.size() == cdiags.size());
			for (std::size_t i = 0; i < viaDoc.size() && i < cdiags.size(); i++)
				CHECK(shcl::format_diagnostic(viaDoc[i]) == shcl::format_diagnostic(cdiags[i]));
		}
		auto strictWith = shcl::Document::load_and_validate_with("port: x\n", vschema, shcl::Strictness::Strict);
		CHECK(strictWith.strict_failed() && strictWith.error_count() == 1 && strictWith.diagnostics()[0].code == "V003");
		auto emptyWith = shcl::Document::load_and_validate_with("a: 1\n", shcl::Document::parse(""), shcl::Strictness::Standard).diagnostics();
		CHECK(emptyWith.size() == 1 && emptyWith[0].code == "V001");
	}

	// A read must stay usable after the document it came from is gone; the
	// datetime one used to hand back a pointer into the freed arena.
	shcl::Read<shcl::DateTime> outlives;
	{
		auto tmp = shcl::Document::parse("t: 2026-08-02T10:20:30.123456789Z\n");
		outlives = tmp.read_datetime("t");
		// read_datetime is the structured read, matching every other binding;
		// read_datetime_str is the textual one. The old backwards pair is gone.
		CHECK(tmp.read_datetime_str("t").value == outlives.value.str());
	}
	CHECK(outlives.status == shcl::Status::Good);
	CHECK(outlives.value.str() == "2026-08-02T10:20:30.123456789Z");
	auto copied = outlives;
	CHECK(copied.value.str() == outlives.value.str());
	auto moved = std::move(copied);
	CHECK(moved.value == outlives.value && moved.value.frac == std::string("123456789"));

	// Writes, each read back through the veneer. A document from a parse could
	// not be written at all before the veneer had setters.
	{
		auto w = shcl::Document::parse("port: 8080\n");
		CHECK(w.set_int("port", 9090) == S::Ok && w.get_or<int64_t>("port", 0) == 9090);
		CHECK(w.set_float("ratio", 0.25) == S::Ok && w.get_or<double>("ratio", 0) == 0.25);
		CHECK(w.set_float("inf", std::numeric_limits<double>::infinity()) == S::NotFinite && !w.exists("inf"));
		CHECK(w.set_bool("on", true) == S::Ok && w.get_or<bool>("on", false));
		CHECK(w.set_string("name", "a, b") == S::Ok && w.read_string("name").value == "a, b");
		CHECK(w.set_raw("q", "select 1", "sql") == S::Ok && w.get_raw_or("q", "") == "select 1" && w.get_raw_info_or("q", "") == "sql");
		CHECK(w.set_raw("q2", "x", "c#") == S::BadRawInfo && !w.exists("q2"));
		CHECK(w.set_int_array("ports", {80, 443}) == S::Ok && w.read_int_array("ports").value == std::vector<int64_t>({80, 443}));
		CHECK(w.set_float_array("fs", {1.5, 2}) == S::Ok && w.read_float_array("fs").value == std::vector<double>({1.5, 2}));
		CHECK(w.set_bool_array("flags", {true, false, true}) == S::Ok && w.read_bool_array("flags").value == std::vector<bool>({true, false, true}));
		CHECK(w.set_string_array("tags", {"red", "a,b", ""}) == S::Ok && w.read_string_array("tags").value == std::vector<std::string>({"red", "a,b", ""}));
		CHECK(w.set_stacked("tags", true) == S::Ok && w.to_canonical().find("tags:\n\t- red\n") != std::string::npos && w.read_string_array("tags").value == std::vector<std::string>({"red", "a,b", ""}));
		CHECK(w.set_stacked("tags", false) == S::Ok && w.to_canonical().find("tags: [red, ") != std::string::npos);
		CHECK(w.set_stacked("tags(*)", true) == S::Wildcard);
		CHECK(w.set_literal("lit", "[80, 443] # two") == S::NotOneValue && !w.exists("lit"));
		CHECK(w.set_literal("lit", "x#y") == S::NotOneValue && !w.exists("lit"));
		CHECK(w.set_literal("lit", "[80, 443]") == S::Ok && w.read_int_array("lit").value == std::vector<int64_t>({80, 443}));
		CHECK(w.set_literal("lit3", "80, 443") == S::NotOneValue && !w.exists("lit3"));
		CHECK(w.set_literal("lit2", "\"open") == S::NotOneValue && !w.exists("lit2"));
		auto stamps = shcl::Document::parse("t: [2026-08-02T10:20:30.5Z, 2026-09-01]\n").read_datetime_array("t");
		CHECK(stamps.ok() && stamps.value.size() == 2);
		CHECK(w.set_datetime("when", stamps.value[0]) == S::Ok && w.read_datetime_str("when").value == "2026-08-02T10:20:30.5Z");
		CHECK(w.set_datetime_array("whens", stamps.value) == S::Ok && w.read_datetime_array_str("whens").value == std::vector<std::string>({"2026-08-02T10:20:30.5Z", "2026-09-01"}));
		CHECK(w.set_datetime("never", shcl::DateTime()) == S::BadDateTime && w.set_datetime_array("nevers", {stamps.value[1], shcl::DateTime()}) == S::BadDateTime);
		CHECK(w.set_empty("blank") == S::Ok && w.read_string("blank").status == shcl::Status::Empty);
		CHECK(w.set_comment("port", "the port") == S::Ok && w.to_canonical().find("# the port\nport: 9090\n") != std::string::npos);
		CHECK(w.set_comment("port", "two\nlines") == S::BadComment);
		CHECK(w.clear_comments("port") == 1 && w.to_canonical().find("# the port") == std::string::npos);
		CHECK(w.set_banner(true) == 0 && w.to_canonical().find("## This config file format is SHCL.\n") != std::string::npos);
		CHECK(w.set_banner(false) == 1 && w.to_canonical().find("##") == w.to_canonical().find(shcl::STAMP_LINE));
		// The save that keeps lines: an edit touches its own line only, a
		// document not loaded for it writes the canonical form.
		auto kept = shcl::Document::parse_keep_lines("Name:   \"x\"   # c\nblock:\n    a: 1\n", shcl::Strictness::Standard);
		CHECK(kept.to_text_keep_lines() == std::make_tuple(shcl::SaveResult::Ok, std::string("Name:   \"x\"   # c\nblock:\n    a: 1\n## SHCL format 3.0\n"), true));
		CHECK(kept.set_int("block.a", 2) == S::Ok && kept.set_int("block.b", 3) == S::Ok);
		CHECK(kept.to_text_keep_lines() == std::make_tuple(shcl::SaveResult::Ok, std::string("Name:   \"x\"   # c\nblock:\n    a: 2\n    b: 3\n## SHCL format 3.0\n"), true));
		CHECK(w.to_text_keep_lines() == std::make_tuple(shcl::SaveResult::Ok, w.to_canonical(), false));
		CHECK(w.set_int("a(*)", 1) == S::Wildcard && w.check_set_path("a(*)") == S::Wildcard);
		CHECK(w.set_int("a[x]", 1) == S::BadPath && w.check_set_path("a[x]") == S::BadPath);
		// A repeated path is refused; an index picks one.
		auto twice = shcl::Document::parse("p: 1\np: 2\n");
		CHECK(twice.set_int("p", 9) == S::Multiple && twice.check_set_path("p") == S::Multiple);
		CHECK(twice.set_int("p(1)", 9) == S::Ok && twice.get_or<int64_t>("p(1)", 0) == 9);
		// A refused value leaves the path check at Ok, as the setter notes say.
		CHECK(w.set_float("nan", std::numeric_limits<double>::quiet_NaN()) == S::NotFinite && w.check_set_path("nan") == S::Ok);
		CHECK(w.set_literal("lit", "a, b") == S::NotOneValue && w.check_set_path("lit") == S::Ok);
		CHECK(w.set_string("u8", "a\xff" "b") == S::NotUtf8 && w.check_set_path("u8") == S::Ok);
		// The two E028 reasons, one from the path and one from the value.
		CHECK(w.set_int("ports.x", 1) == S::UnderArray && w.check_set_path("ports.x") == S::UnderArray);
		CHECK(w.set_int("hc.x", 1) == S::Ok && w.set_int_array("hc", {1}) == S::HasChildren);
		CHECK(std::string(shcl::to_string(S::Ok)) == "Ok" && std::string(shcl::to_string(S::NoReadBack)) == "NoReadBack" && static_cast<int>(S::NoReadBack) == 17);
		CHECK(std::string(shcl::to_string(S::RawBlock)) == "RawBlock" && static_cast<int>(S::RawBlock) == 18);
		CHECK(w.remove("blank") == 1 && !w.exists("blank") && w.remove("blank") == 0);

		// A default form leaves a present field alone and still says whether the
		// value could have been written there.
		CHECK(w.set_int_default("port", 1) == S::Ok && w.get_or<int64_t>("port", 0) == 9090);
		CHECK(w.set_float_default("ratio", std::numeric_limits<double>::infinity()) == S::NotFinite && w.get_or<double>("ratio", 0) == 0.25);
		CHECK(w.set_int_default("d.i", 1) == S::Ok && w.set_float_default("d.f", 0.5) == S::Ok && w.set_bool_default("d.b", false) == S::Ok);
		CHECK(w.set_string_default("d.s", "x") == S::Ok && w.set_literal_default("d.l", "[1, 2]") == S::Ok && w.set_raw_default("d.r", "body", "") == S::Ok);
		CHECK(w.set_datetime_default("d.t", stamps.value[1]) == S::Ok && w.set_int_array_default("d.ia", {1}) == S::Ok && w.set_float_array_default("d.fa", {1.5}) == S::Ok);
		CHECK(w.set_bool_array_default("d.ba", {true}) == S::Ok && w.set_string_array_default("d.sa", {"s"}) == S::Ok && w.set_datetime_array_default("d.ta", stamps.value) == S::Ok);
		CHECK(w.set_string_default("d.s", "y") == S::Ok && w.get_or<std::string>("d.s", "") == "x");

		// All of it survives a save and a reload.
		auto back = shcl::Document::parse(w.to_canonical());
		CHECK(back.to_canonical() == w.to_canonical() && back.error_count() == 0);
		CHECK(back.get_or<int64_t>("d.i", 0) == 1 && back.get_or<double>("d.f", 0) == 0.5 && !back.get_or<bool>("d.b", true));
		CHECK(back.get_or<std::vector<int64_t>>("d.l", {}) == std::vector<int64_t>({1, 2}) && back.get_raw_or("d.r", "") == "body");
		CHECK(back.get_or<std::vector<std::string>>("tags", {}) == std::vector<std::string>({"red", "a,b", ""}));
		CHECK(back.read_datetime_array_str("d.ta").value == w.read_datetime_array_str("whens").value);
	}

	// The tokenizer, as `shcl tokens` shows a line.
	{
		shcl::Tokens tok;
		const std::string line = "srv(\"a b\").port: 80, '', , x # note";
		shcl::tokenize(line, ':', false, shcl::Rules::Current, tok);
		CHECK(tok.segments.size() == 2 && !tok.fault_at && !tok.capped && !tok.bracket_selector);
		CHECK(tok.segments[0].selector && tok.segments[0].selector->quote == shcl::Quote::Double);
		CHECK(line.substr(tok.segments[0].selector->start, tok.segments[0].selector->end - tok.segments[0].selector->start) == "a b");
		CHECK(line.substr(tok.segments[1].name.start, tok.segments[1].name.end - tok.segments[1].name.start) == "port");
		CHECK(!tok.segments[1].selector && tok.sep && line[*tok.sep] == ':');
		CHECK(tok.comment && line[*tok.comment] == '#');
		CHECK(line.substr(tok.value_start, tok.value_end - tok.value_start) == "80, '', , x");
		// Four pieces, and the empty bare one is not an element.
		CHECK(tok.elements.size() == 4 && tok.elements[1].quote == shcl::Quote::Single && tok.element_count() == 3);
		shcl::tokenize_value(line, *tok.sep + 1, shcl::Rules::Current, tok);
		CHECK(tok.segments.empty() && tok.elements.size() == 4 && tok.comment && line[*tok.comment] == '#');
		shcl::tokenize("*.port", '=', true, shcl::Rules::Current, tok);
		CHECK(tok.segments.size() == 2 && tok.segments[0].star && !tok.sep);
		shcl::tokenize("a(b: 1", ':', false, shcl::Rules::Current, tok);
		CHECK(tok.fault_at && std::string(tok.fault_why) == "unterminated selector");
		tok.cap = 1;
		shcl::tokenize("a: 1, 2, 3", ':', false, shcl::Rules::Current, tok);
		CHECK(tok.capped && tok.cap == 1 && !tok.fault_at && tok.fault_why == nullptr);
		tok.cap = 0;
		// A bracket array, a backtick value, and a bare name that needs quotes.
		shcl::tokenize("a: [1, `b`", ':', false, shcl::Rules::Current, tok);
		CHECK(tok.array && *tok.array == 3 && tok.array_fault_at && std::string(tok.array_fault_why) == "no closing ']' on the line");
		CHECK(tok.elements.size() == 2 && tok.elements[1].quote == shcl::Quote::Backtick && !tok.misspelled);
		shcl::tokenize("404: x", ':', false, shcl::Rules::Current, tok);
		CHECK(tok.misspelled && *tok.misspelled == 0 && !tok.array && !tok.array_fault_at);
		// A selector in brackets, the old spelling, still reads, and is noted.
		shcl::tokenize("a(x).b[y].c: 1", ':', false, shcl::Rules::Current, tok);
		CHECK(tok.bracket_selector && *tok.bracket_selector == 6 && tok.segments.size() == 3 && tok.segments[1].selector);
	}

	// The hints a schema disavows, dropped from a parsed document by hand.
	{
		auto reps = shcl::Document::parse("host: a\nhost: b\n");
		auto count = [](const shcl::Document &d, const char *code) { std::size_t n = 0; for (const auto &g : d.diagnostics()) if (g.code == code) n++; return n; };
		CHECK(count(reps, "H001") == 1);
		shcl::suppress_declared_repeats(shcl::Document::parse("field: host\n\trepeat: [0, 5]\n"), reps);
		CHECK(count(reps, "H001") == 0);
		auto parts = shcl::Document::parse("s: a\n\tx: 1\nt: 1\ns: a\n\ty: 2\n");
		CHECK(count(parts, "H002") == 1);
		shcl::suppress_declared_reopens(shcl::Document::parse("field: s\n\treopen: true\nfield: s.x\nfield: s.y\nfield: t\n"), parts);
		CHECK(count(parts, "H002") == 0);
	}

	// A moved-from Document holds nothing, and says so.
	{
		auto given = shcl::Document::parse("port: 1\n");
		auto taken = std::move(given);
		CHECK(!given && taken && taken.get_or<int64_t>("port", 0) == 1); // NOLINT(bugprone-use-after-move): the moved-from state is the test
	}

#ifndef SHCL_NO_FILE_IO
	// The file tier through the veneer: the load status, the strictness form,
	// the lost count, and a save gate whose refusal is a value the caller can
	// act on - which is the whole reason save_file is not a bool.
	{
		// TMPDIR is the POSIX spelling; windows sets TEMP/TMP and has no /tmp.
		const char *tmp = std::getenv("TMPDIR");
		if (!tmp || !*tmp) tmp = std::getenv("TEMP");
		if (!tmp || !*tmp) tmp = std::getenv("TMP");
		std::string dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/shcl-veneer-" + std::to_string((long)getpid());
#ifdef _WIN32
		CHECK(_mkdir(dir.c_str()) == 0);
#else
		CHECK(mkdir(dir.c_str(), 0700) == 0);
#endif
		std::string f = dir + "/t.shcl";
		auto [absent, absentSt] = shcl::Document::load_file(f);
		CHECK(absent && absentSt == shcl::FileStatus::NotFound && absent.to_canonical() == std::string(shcl::STAMP_LINE) + "\n");
		CHECK(std::string(shcl::to_string(absentSt)) == "NotFound");
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		{ FILE *fh = std::fopen(f.c_str(), "wb"); CHECK(fh && std::fputs("pct: 50%\n", fh) != EOF && std::fclose(fh) == 0); }
		auto [strict, strictSt] = shcl::Document::load_file_with(f, shcl::Strictness::Loose);
		CHECK(strictSt == shcl::FileStatus::Clean && strict.read_float("pct").value == 0.5);
		CHECK(shcl::read_file(f) == std::make_pair(std::string("pct: 50%\n"), shcl::FileStatus::Clean));
		CHECK(shcl::read_file(f, 8) == std::make_pair(std::string(), shcl::FileStatus::Unreadable));
		CHECK(strict.lost_count() == 0);
		CHECK(strict.save_file(f) == shcl::SaveResult::Ok);
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		{ FILE *fh = std::fopen(f.c_str(), "wb"); CHECK(fh && std::fputs("a:   1\n", fh) != EOF && std::fclose(fh) == 0); }
		auto [keeping, keepingSt] = shcl::Document::load_file_keep_lines(f, shcl::Strictness::Standard);
		CHECK(keepingSt == shcl::FileStatus::Clean && keeping.set_int("b", 2) == S::Ok);
		CHECK(keeping.save_file_keep_lines(f) == std::make_pair(shcl::SaveResult::Ok, true));
		CHECK(shcl::read_file(f).first == "a:   1\n\nb: 2\n## SHCL format 3.0\n");
		// Strict fails the load from every entry point the same way:
		// strict_failed() on what each hands back (2026100717500012).
		{
			const std::string bad = ": nope\nport: 1\n", sch = "field: port\n\ttype: int\n";
			CHECK(shcl::write_file_atomic(f, bad) == shcl::WriteStatus::Ok);
			for (auto lv : {shcl::Strictness::Standard, shcl::Strictness::Strict}) {
				bool want = lv == shcl::Strictness::Strict;
				auto [sfd, fst] = shcl::Document::load_file_with(f, lv);
				auto [kd, kst] = shcl::Document::load_file_keep_lines(f, lv);
				const shcl::Document *all[] = {&sfd, &kd};
				auto pw = shcl::Document::parse_with(bad, lv), pl = shcl::Document::parse_limited(bad, lv, 0, 0, 0);
				auto pk = shcl::Document::parse_keep_lines(bad, lv), lav = shcl::Document::load_and_validate(bad, sch, lv);
				auto lavw = shcl::Document::load_and_validate_with(bad, shcl::Document::parse(sch), lv);
				const shcl::Document *more[] = {&pw, &pl, &pk, &lav, &lavw};
				CHECK(fst == shcl::FileStatus::HadErrors && kst == shcl::FileStatus::HadErrors);
				for (auto *d : all) CHECK(d->strict_failed() == want && d->error_count() == 1 && d->get_or<std::int64_t>("port", 0) == 1);
				for (auto *d : more) CHECK(d->strict_failed() == want && d->error_count() == 1 && d->get_or<std::int64_t>("port", 0) == 1);
			}
			CHECK(shcl::Document::load_and_validate("port: x\n", sch, shcl::Strictness::Strict).strict_failed());
			CHECK(shcl::Document::load_and_validate_with("port: x\n", shcl::Document::parse(sch), shcl::Strictness::Strict).strict_failed());
			auto [nd, nst] = shcl::Document::load_file_with(dir + "/none.shcl", shcl::Strictness::Strict);
			CHECK(nst == shcl::FileStatus::NotFound && !nd.strict_failed());
		}
		// An indent matching no level is lost when it is tabs; one holding a
		// space is kept as written.
		CHECK(shcl::Document::parse("a:\n\tb: 1\n  c: 2\n").lost_count() == 0);
		auto lost = shcl::Document::parse("a:\n\t\tb: 1\n\tc: 2\n");
		CHECK(lost.lost_count() == 1);
		CHECK(lost.save_file(f) == shcl::SaveResult::Refused);
		// lost never read what is there.
		std::remove(f.c_str());
		CHECK(lost.save_file_lossy(f) == shcl::SaveResult::Ok);
		CHECK(strict.save_file(dir + "/nope/t.shcl") == shcl::SaveResult::Failed);
		// A failed write says why, and a refusal is no write failure.
		shcl::WriteStatus why = shcl::WriteStatus::Other;
		CHECK(strict.save_file(dir + "/nope/t.shcl", &why) == shcl::SaveResult::Failed && why == shcl::WriteStatus::NotFound);
		CHECK(strict.save_file_lossy(dir, &why) == shcl::SaveResult::Failed && why == shcl::WriteStatus::IsDirectory);
		CHECK(keeping.save_file_keep_lines(dir + "/nope/t.shcl", &why).first == shcl::SaveResult::Failed && why == shcl::WriteStatus::NotFound);
		CHECK(lost.save_file(dir + "/nope/t.shcl", &why) == shcl::SaveResult::Refused && why == shcl::WriteStatus::Ok);
		CHECK(std::string(shcl::to_string(shcl::WriteStatus::PermissionDenied)) == "PermissionDenied");
		CHECK(shcl::write_file_atomic(f, "not: a save\n") == shcl::WriteStatus::Ok && shcl::read_file(f).first == "not: a save\n");
		CHECK(shcl::write_file_atomic(f, "") == shcl::WriteStatus::Ok && shcl::read_file(f) == std::make_pair(std::string(), shcl::FileStatus::Clean));
		CHECK(shcl::write_file_atomic(dir + "/nope/t.shcl", "x") == shcl::WriteStatus::NotFound);
		auto dirUp = shcl::upgrade_file(dir, std::nullopt, true).second;
		CHECK(dirUp && dirUp->kind == shcl::UpgradeErrorKind::Io && dirUp->status == shcl::WriteStatus::IsDirectory);
		// upgrade_file keeps the original under the timestamped name and
		// writes the fresh text; the name is never written over.
		CHECK(shcl::write_file_atomic(f, "tags: a, b\n") == shcl::WriteStatus::Ok);
		std::string bk = dir + "/t_backup_20261004-001500_format-v2.shcl";
		CHECK(shcl::backup_file_name(f, 2) == bk);
		auto [upf, upErr] = shcl::upgrade_file(f, std::nullopt, true);
		CHECK(!upErr && upf.backup == bk && shcl::read_file(bk).first == "tags: a, b\n" && shcl::read_file(f).first == upf.text);
		auto [upAgain, upAgainErr] = shcl::upgrade_file(f, std::nullopt, true);
		CHECK(!upAgainErr && upAgain.current && upAgain.backup.empty());
		auto [taken, takenErr] = shcl::write_backup(f, "x\n", 2);
		CHECK(taken.empty() && takenErr && takenErr->kind == shcl::UpgradeErrorKind::BackupTaken && takenErr->message.rfind(bk, 0) == 0);
		// The file and its text swapped write nothing (2026101807501110), so
		// the folder the text names stays empty and comes off. Windows takes no
		// newline or colon in a name, so there the refusal isn't NotFound, and
		// a read of the backup name fails some other way.
		std::string swapDir = dir + "/swap";
#ifdef _WIN32
		CHECK(_mkdir(swapDir.c_str()) == 0);
#else
		CHECK(mkdir(swapDir.c_str(), 0700) == 0);
#endif
		std::string swappedText = swapDir + "/port: 80\nhost: x\n";
		auto [swapped, swappedErr] = shcl::write_backup(swappedText, f, 3);
		CHECK(swapped.empty() && swappedErr);
#ifndef _WIN32
		CHECK(swappedErr && swappedErr->kind == shcl::UpgradeErrorKind::NotFound);
#endif
		CHECK(rmdir(swapDir.c_str()) == 0);
		CHECK(shcl::upgrade_file(dir + "/none.shcl", std::nullopt, true).second->kind == shcl::UpgradeErrorKind::NotFound);
		CHECK(shcl::write_file_atomic(f, "a: x,y\nb: \"q\n") == shcl::WriteStatus::Ok);
		vn_mtime(f, 1788220800);
		auto [amb2, amb2Err] = shcl::upgrade_file(f, std::nullopt, true);
		CHECK(amb2Err && amb2Err->kind == shcl::UpgradeErrorKind::Ambiguous && amb2Err->count == 1 && amb2.text.empty());
		CHECK(shcl::write_file_atomic(f, "a: 1\nb 2\n##    Format   3\n") == shcl::WriteStatus::Ok);
		auto [left2, left2Err] = shcl::upgrade_file(f, "2.0", true);
		CHECK(left2Err && left2Err->kind == shcl::UpgradeErrorKind::ErrorsLeft && left2Err->lines == std::vector<std::size_t>{2} && left2.text.empty());
		CHECK(left2Err && left2Err->message == f + ": line(s) 2 would still have an error once converted from 2.x; nothing written");
		CHECK(shcl::read_file(f).first == "a: 1\nb 2\n##    Format   3\n");
		std::remove(bk.c_str());
		std::remove(f.c_str());
		rmdir(dir.c_str());
	}
#endif

	// The veneer hands the core's read memory back on the next read, so a read
	// loop on one long-lived Document stays flat instead of climbing until the
	// Document is destroyed.
	{
		auto held = shcl::Document::parse("ports: [80, 443, 8080]\n");
		for (int i = 0; i < 20000; i++) {
			auto r = held.read_int_array("ports");
			CHECK(r.status == shcl::Status::Good && r.value.size() == 3);
			if (r.status != shcl::Status::Good) break;
		}
		std::size_t held_bytes = 0;
		for (const ShclBlock *b = shcl::detail::Access::doc(held)->reads.head; b; b = b->next) held_bytes += b->used;
		CHECK(held_bytes <= 4096);
		// The canonical text is a read result too. 200 copies of a 30 KB
		// document held at once would be 6 MB; released per call it is one.
		std::string big;
		for (int i = 0; i < 2000; i++) big += "key" + std::to_string(i) + ": value" + std::to_string(i) + "\n";
		auto heldBig = shcl::Document::parse(big);
		for (int i = 0; i < 200; i++) CHECK(heldBig.to_canonical().size() == big.size() + shcl::STAMP_LINE.size() + 1);
		held_bytes = 0;
		for (const ShclBlock *b = shcl::detail::Access::doc(heldBig)->reads.head; b; b = b->next) held_bytes += b->used;
		CHECK(held_bytes <= 2 * big.size());
	}

#ifndef SHCL_NO_FILE_IO
	// read_named_schema hands the core's answer over whole: status, text,
	// the resolved path, the line and the message. The rules themselves are
	// the C runner's to pin.
	{
		const char *tmp = std::getenv("TMPDIR");
		if (!tmp || !*tmp) tmp = std::getenv("TEMP");
		if (!tmp || !*tmp) tmp = std::getenv("TMP");
		if (!tmp || !*tmp) tmp = "/tmp";
		const std::string sp = std::string(tmp) + "/shcl-veneer-named-" + std::to_string(static_cast<long>(getpid())) + ".shcl";
		// codeql[cpp/world-writable-file-creation] a test's scratch file, made the way fopen makes any file
		if (std::FILE *sf = std::fopen(sp.c_str(), "wb")) {
			std::fputs("field: port\n", sf);
			std::fclose(sf);
		}
		auto ns = shcl::read_named_schema("a: 1\n##    Schema   " + sp + "\n", "cfg.shcl");
		CHECK(ns.status == shcl::SchemaStatus::Good && ns.text == "field: port\n" && ns.path == sp && ns.line == 2 && ns.message.empty());
		std::remove(sp.c_str());
		ns = shcl::read_named_schema("a: 1\n##    Schema   gone.shcl\n", "-");
		CHECK(ns.status == shcl::SchemaStatus::FileNotFound && ns.path == "./gone.shcl" && ns.message.rfind("./gone.shcl: ", 0) == 0);
		CHECK(shcl::read_named_schema("a: 1\n", "cfg.shcl").status == shcl::SchemaStatus::NotFound);
		CHECK(shcl::read_named_schema("##    Schema\n", "cfg.shcl").line == 1);
		CHECK(shcl::read_named_schema("##    Schema   https://x/s\n", "").status == shcl::SchemaStatus::Url);
		CHECK(std::string(shcl::to_string(shcl::SchemaStatus::TooLarge)) == "TooLarge");
	}
#endif
	// kind() and read_kind() pass the core's answer and status through.
	{
		using K = shcl::ValueKind;
		auto kd = shcl::Document::parse("name: demo\ntags: [a]\nnotes: ~~~\n\tx\n\t~~~\nsrv:\n\thost: h\nsite: a\nsite: b\n");
		CHECK(kd.kind("name") == K::Scalar && kd.kind("tags") == K::Array && kd.kind("notes") == K::Raw && kd.kind("srv") == K::Empty);
		auto kr = kd.read_kind("tags");
		CHECK(kr.value == K::Array && kr.status == shcl::Status::Good);
		CHECK(kd.read_kind("srv").value == K::Empty && kd.read_kind("srv").status == shcl::Status::Good);
		CHECK(kd.read_kind("site").value == K::Empty && kd.read_kind("site").status == shcl::Status::Multiple);
		CHECK(kd.read_kind("nope").status == shcl::Status::NotFound && kd.read_kind("site..port").status == shcl::Status::BadPath);
		CHECK(kd.kind("nope") == K::Empty);
		CHECK(std::string(shcl::to_string(K::Empty)) == "Empty" && std::string(shcl::to_string(K::Raw)) == "Raw");
	}

	CHECK(late == 0);
	if (fails) std::fprintf(stderr, "veneer: %d failure(s)\n", fails);
	else std::printf("veneer: ok\n");
	const int smoke = test_id_end(fails);
	fails = 0;
	const int threads = reads_from_several_threads();
	fails = 0;
	const int stamped = a_save_names_this_format();
	fails = 0;
	const int no_text = a_newer_format_document_gives_no_text();
	fails = 0;
	const int found = a_file_format_comes_from_its_stamp_and_mtime();
	fails = 0;
	const int whole = a_whole_stamp_beats_a_major_alone_or_a_pin_of_its_format();
	fails = 0;
	const int odd_spelling = a_whole_stamp_beats_another_spelling_of_its_format();
	fails = 0;
	const int no_format = a_written_stamp_decides_and_any_other_is_ignored();
	fails = 0;
	const int upconv = an_upgrade_converts_from_the_format_its_mtime_gives();
	fails = 0;
	const int told = a_caller_names_the_format_with_from();
	fails = 0;
	const int mig_from = migrate_reads_from_as_upgrade_does();
	fails = 0;
	const int bad_from = a_from_that_names_no_format_is_refused();
	fails = 0;
	const int unfinished = migrate_says_when_it_could_not_finish();
	fails = 0;
	const int backup_nul = a_backup_name_keeps_a_nul();
	fails = 0;
#ifndef SHCL_NO_FILE_IO
	const int changed = a_save_over_a_file_changed_since_the_load_is_refused();
	fails = 0;
	const int spellings = a_changed_check_knows_its_file_by_any_spelling();
	fails = 0;
	const int names = a_long_or_non_ascii_name_reads_and_saves_as_a_short_one();
	fails = 0;
	const int created = a_create_only_save_refuses_a_file_already_there();
	fails = 0;
	const int raced = a_create_only_save_that_loses_the_race_is_told_the_file_is_there();
	fails = 0;
	const int found_none = a_save_that_found_no_file_does_not_replace_one();
	fails = 0;
	const int newer = a_newer_format_document_saves_nowhere();
	fails = 0;
	const int old_saves = a_save_of_an_older_format_file_refuses_and_names_the_line();
	fails = 0;
	const int merge_old = a_merge_of_an_older_format_layer_refuses_its_save();
	fails = 0;
	const int stamp3_from = a_migrate_load_from_older_of_a_major_3_stamp_names_the_lines_and_its_save_refuses();
	fails = 0;
	const int pin_from = a_migrate_load_with_a_pins_from_of_a_clean_file_stamped_3_0_reads_it_as_the_upgrade_leaves_it();
	fails = 0;
	const int raw_stamp = a_raw_body_line_like_a_format_line_that_the_conversion_changes_refuses_the_save();
	fails = 0;
	const int newer_pin = a_pins_from_leaves_a_file_stamped_newer_as_it_is();
	fails = 0;
	const int migrating = a_load_that_migrates_saves_through_the_guards();
	fails = 0;
	const int with_banner = a_save_can_add_the_info_block();
	fails = 0;
	const int no_banner = upgrade_can_leave_the_info_block_off();
	fails = 0;
	const int beside = upgrade_file_refuses_fields_beside_an_item();
	fails = 0;
	return beside | changed | spellings | names | created | raced | found_none | newer | old_saves | merge_old | stamp3_from | pin_from | raw_stamp | newer_pin | migrating | with_banner | no_banner | a_path_holding_a_nul_is_refused() | threads | stamped | no_text | found | whole | odd_spelling | no_format | upconv | told | mig_from | bad_from | unfinished | backup_nul | smoke;
#else
	return threads | stamped | no_text | found | whole | odd_spelling | no_format | upconv | told | mig_from | bad_from | unfinished | backup_nul | smoke;
#endif
}
