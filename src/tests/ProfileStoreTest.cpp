/*
 * Standalone tests for ProfileStore (the SQLite profile storage layer).
 *
 * Build with the ProfileStoreTest CMake target (-DWITH_PROFILESTORE_TESTS=ON)
 * and run it with a scratch directory as its only argument:
 *
 *     ./ProfileStoreTest /tmp/pstest
 *
 * Every test prints PASS/FAIL; the exit code is the number of failures.
 */

#include "Etterna/Models/Misc/ProfileStore.h"

#include <SQLiteCpp/SQLiteCpp.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#define HAVE_FORK 1
#endif

using namespace ProfileStore;

static int g_failures = 0;
static std::string g_dir;

#define CHECK(cond, msg)                                                       \
	do {                                                                       \
		if (!(cond)) {                                                         \
			std::cout << "    check failed: " << #cond << " -- " << (msg)      \
					  << "\n";                                                 \
			return false;                                                      \
		}                                                                      \
	} while (0)

static void
Run(const char* name, const std::function<bool()>& fn)
{
	bool ok = false;
	try {
		ok = fn();
	} catch (std::exception& e) {
		std::cout << "    exception: " << e.what() << "\n";
	}
	std::cout << (ok ? "PASS " : "FAIL ") << name << std::endl;
	if (!ok)
		++g_failures;
}

static auto
Path(const std::string& name) -> std::string
{
	return g_dir + "/" + name;
}

/* ------------------------------------------------------------------------ */
/* Random data                                                              */
/* ------------------------------------------------------------------------ */

struct Gen
{
	std::mt19937_64 rng;
	explicit Gen(uint64_t seed)
	  : rng(seed)
	{
	}
	auto U(uint64_t n) -> uint64_t { return n == 0 ? 0 : rng() % n; }
	auto Chance(int pct) -> bool { return static_cast<int>(U(100)) < pct; }

	auto Str(size_t maxLen = 24) -> std::string
	{
		static const std::vector<std::string> specials = {
			"",
			"'",
			"\"",
			"'; DROP TABLE scores; --",
			"\\",
			"\n\r\t",
			std::string("nul\0inside", 10),
			"\xe3\x81\x82\xe3\x81\x84\xe3\x81\x86", // Japanese
			"\xf0\x9f\x8e\xb5",						// emoji
			"<xml attr=\"x\">&amp;</xml>",
			"\xff\xfe invalid utf8 \xc3",
			std::string(5000, 'x'),
		};
		if (Chance(15))
			return specials[U(specials.size())];
		std::string s;
		const auto len = U(maxLen + 1);
		for (size_t i = 0; i < len; ++i)
			s += static_cast<char>(32 + U(95));
		return s;
	}
	auto Key(char prefix) -> std::string
	{
		static const char* hex = "0123456789abcdef";
		std::string s(1, prefix);
		for (int i = 0; i < 40; ++i)
			s += hex[U(16)];
		return s;
	}
	auto Float() -> float
	{
		switch (U(12)) {
			case 0:
				return 0.F;
			case 1:
				return std::numeric_limits<float>::quiet_NaN();
			case 2:
				return std::numeric_limits<float>::infinity();
			case 3:
				return -std::numeric_limits<float>::infinity();
			case 4:
				return std::numeric_limits<float>::denorm_min();
			case 5:
				return (std::numeric_limits<float>::max)();
			case 6:
				return -(std::numeric_limits<float>::max)();
			case 7:
				return 1.F;
			default: {
				float f;
				uint32_t bits = static_cast<uint32_t>(rng());
				std::memcpy(&f, &bits, sizeof f);
				if (std::isnan(f))
					f = 0.5F;
				return f;
			}
		}
	}
	auto Int() -> int
	{
		switch (U(6)) {
			case 0:
				return 0;
			case 1:
				return (std::numeric_limits<int>::max)();
			case 2:
				return (std::numeric_limits<int>::min)();
			case 3:
				return -1;
			default:
				return static_cast<int>(U(100000));
		}
	}

	auto Score() -> ScoreRecord
	{
		ScoreRecord s;
		s.chartKey = Key('X');
		s.rateKey = static_cast<int>(U(30) * 500 + 5000);
		s.scoreKey = Key('S');
		s.ssrCalcVersion = Int();
		s.grade = Str(8);
		s.wifeScore = Float();
		s.wifePoints = Float();
		s.ssrNormPercent = Float();
		s.judgeScale = Float();
		s.noChordCohesion = Chance(50);
		s.etternaValid = Chance(50);
		s.dsFlag = Chance(50);
		s.stageSeed = Int();
		s.playedSeconds = Float();
		s.maxCombo = Chance(10) ? 4294967295LL : static_cast<int64_t>(U(5000));
		s.modifiers = Str(60);
		s.machineGuid = Str(16);
		s.dateTime = Str(19);
		s.topScore = static_cast<int>(U(3));
		s.wifeVersion = Int();
		for (auto& v : s.tapNoteScores)
			v = Int();
		for (auto& v : s.tapNoteScoresNormalized)
			v = Int();
		for (auto& v : s.holdNoteScores)
			v = Int();
		for (auto& v : s.skillsetSSRs)
			v = Float();
		s.validationKeyBrittle = Str(40);
		s.validationKeyWeak = Str(40);
		const auto ups = U(4);
		for (uint64_t i = 0; i < ups; ++i)
			s.uploadedServers.push_back(Str(30));
		return s;
	}

	auto Snap(size_t scores) -> Snapshot
	{
		Snapshot s;
		auto& g = s.general;
		g.displayName = Str();
		g.lastUsedHighScoreName = Str();
		g.guid = Str(16);
		g.sortOrder = Str(10);
		g.lastDifficulty = Str(10);
		g.lastStepsType = Str(10);
		g.lastSong = Str(60);
		g.currentCombo = Int();
		g.totalSessions = Int();
		g.totalSessionSeconds = Int();
		g.totalGameplaySeconds = Int();
		g.lastPlayedMachineGuid = Str();
		g.lastPlayedDate = Str();
		g.lastRankedChartkeyCheck = Str();
		g.totalDancePoints = Int();
		g.numToasties = Int();
		g.totalTapsAndHolds = Int();
		g.totalJumps = Int();
		g.totalHolds = Int();
		g.totalRolls = Int();
		g.totalMines = Int();
		g.totalHands = Int();
		g.totalLifts = Int();
		g.playerRating = Float();
		g.numTotalSongsPlayed = Int();
		for (auto& f : g.playerSkillsets)
			f = Float();
		const auto mods = U(4);
		for (uint64_t i = 0; i < mods; ++i)
			g.defaultModifiers[Str(10)] = Str(80);
		g.hasUserTable = Chance(50);
		g.userTableXml = Str(200);

		auto n = U(20);
		for (uint64_t i = 0; i < n; ++i)
			s.favorites.push_back(Key('X'));
		n = U(20);
		for (uint64_t i = 0; i < n; ++i)
			s.permaMirrors.push_back(Key('X'));
		n = U(30);
		for (uint64_t i = 0; i < n; ++i) {
			GoalRecord gr;
			gr.chartKey = Key('X');
			gr.rate = Float();
			gr.percent = Float();
			gr.priority = Int();
			gr.achieved = Chance(50);
			gr.timeAssigned = Str(19);
			gr.timeAchieved = Str(19);
			gr.scoreKey = Str(41);
			gr.comment = Str(100);
			s.goals.push_back(gr);
		}
		n = U(6);
		for (uint64_t i = 0; i < n; ++i) {
			PlaylistRecord p;
			p.name = Str();
			const auto c = U(15);
			for (uint64_t j = 0; j < c; ++j) {
				PlaylistChartRecord pc;
				pc.chartKey = Key('X');
				pc.pack = Str();
				pc.song = Str();
				pc.difficulty = Str(10);
				pc.rate = Float();
				p.charts.push_back(pc);
			}
			const auto r = U(4);
			for (uint64_t j = 0; j < r; ++j) {
				std::vector<std::string> run;
				const auto len = U(5); // includes empty runs
				for (uint64_t k = 0; k < len; ++k)
					run.push_back(Key('S'));
				p.courseRuns.push_back(run);
			}
			s.playlists.push_back(p);
		}
		for (size_t i = 0; i < scores; ++i) {
			auto sc = Score();
			// cluster scores on charts, like real profiles
			if (!s.scores.empty() && Chance(60))
				sc.chartKey = s.scores[U(s.scores.size())].chartKey;
			// occasionally a duplicate score key: must still be preserved
			if (!s.scores.empty() && Chance(1))
				sc.scoreKey = s.scores.back().scoreKey;
			s.scores.push_back(sc);
		}
		// one chart row per distinct chartkey
		std::vector<std::string> seen;
		for (const auto& sc : s.scores) {
			bool dup = false;
			for (const auto& k : seen)
				if (k == sc.chartKey) {
					dup = true;
					break;
				}
			if (dup)
				continue;
			seen.push_back(sc.chartKey);
			s.charts.push_back({ sc.chartKey, Str(), Str(), Str(10) });
		}
		return s;
	}
};

static auto
ReadFile(const std::string& p) -> std::string
{
	std::ifstream f(p, std::ios::binary);
	return { std::istreambuf_iterator<char>(f), {} };
}

static void
WriteFile(const std::string& p, const std::string& data)
{
	std::ofstream f(p, std::ios::binary | std::ios::trunc);
	f << data;
}

/* ------------------------------------------------------------------------ */
/* Tests                                                                    */
/* ------------------------------------------------------------------------ */

static auto
TestRoundTripFuzz() -> bool
{
	const auto p = Path("fuzz.db");
	RemoveDatabaseFiles(p);
	for (uint64_t seed = 1; seed <= 200; ++seed) {
		Gen g(seed);
		// alternate sizes so a later, smaller write must fully replace a
		// bigger one
		const auto snap = g.Snap(seed % 3 == 0 ? 0 : g.U(400));
		auto w = Write(p, snap);
		CHECK(w.ok(), w.message);
		Snapshot back;
		auto r = Read(p, back);
		CHECK(r.ok(), r.message);
		auto d = Diff(snap, back);
		CHECK(d.empty(), "seed " + std::to_string(seed) + ": " + d);
		auto c = Check(p);
		CHECK(c.ok(), c.message);
		CHECK(CountScores(p) == static_cast<int64_t>(snap.scores.size()),
			  "CountScores");
	}
	return true;
}

static auto
TestEmpty() -> bool
{
	const auto p = Path("empty.db");
	RemoveDatabaseFiles(p);
	Snapshot s;
	auto w = Write(p, s);
	CHECK(w.ok(), w.message);
	Snapshot back;
	auto r = Read(p, back);
	CHECK(r.ok(), r.message);
	CHECK(Diff(s, back).empty(), Diff(s, back));
	return true;
}

static auto
TestDiffDetects() -> bool
{
	Gen g(42);
	auto a = g.Snap(50);
	auto b = a;
	CHECK(Diff(a, b).empty(), "identical");
	b.scores[17].tapNoteScores[3]++;
	CHECK(!Diff(a, b).empty(), "tns change");
	b = a;
	b.scores.pop_back();
	CHECK(!Diff(a, b).empty(), "missing score");
	b = a;
	b.general.defaultModifiers["dance"] = "changed";
	CHECK(!Diff(a, b).empty(), "modifier change");
	b = a;
	b.scores[3].uploadedServers.push_back("x");
	CHECK(!Diff(a, b).empty(), "upload change");
	return true;
}

static auto
TestMissingAndGarbage() -> bool
{
	Snapshot s;
	auto r = Read(Path("does-not-exist.db"), s);
	CHECK(r.status == Status::Missing, StatusToString(r.status));

	const auto garbage = Path("garbage.db");
	WriteFile(garbage, "this is definitely not a sqlite database file at all");
	r = Read(garbage, s);
	CHECK(r.status == Status::Corrupt, StatusToString(r.status));

	const auto empty = Path("zero.db");
	WriteFile(empty, "");
	r = Read(empty, s);
	CHECK(r.status == Status::Corrupt, StatusToString(r.status));
	return true;
}

static auto
TestForeignDatabaseNotClobbered() -> bool
{
	const auto p = Path("foreign.db");
	RemoveDatabaseFiles(p);
	{
		SQLite::Database db(p, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
		db.exec("CREATE TABLE meta (x)");
		db.exec("INSERT INTO meta VALUES ('precious')");
	}
	const auto before = ReadFile(p);
	Gen g(3);
	auto w = Write(p, g.Snap(10));
	CHECK(!w.ok(), "write to a foreign db must be refused");
	CHECK(ReadFile(p) == before, "foreign db modified");
	Snapshot s;
	CHECK(Read(p, s).status == Status::Corrupt, "foreign db read");
	return true;
}

static auto
TestTooNew() -> bool
{
	const auto p = Path("toonew.db");
	RemoveDatabaseFiles(p);
	Gen g(4);
	CHECK(Write(p, g.Snap(20)).ok(), "initial write");
	{
		SQLite::Database db(p, SQLite::OPEN_READWRITE);
		db.exec("PRAGMA user_version=" + std::to_string(SCHEMA_VERSION + 1));
	}
	const auto before = ReadFile(p);
	Snapshot s;
	auto r = Read(p, s);
	CHECK(r.status == Status::TooNew, StatusToString(r.status));
	auto w = Write(p, g.Snap(5));
	CHECK(w.status == Status::TooNew, StatusToString(w.status));
	CHECK(ReadFile(p) == before, "newer db was modified");
	return true;
}

static auto
TestTruncated() -> bool
{
	const auto p = Path("trunc.db");
	RemoveDatabaseFiles(p);
	Gen g(5);
	CHECK(Write(p, g.Snap(2000)).ok(), "write");
	const auto full = ReadFile(p);
	for (size_t cut : { full.size() / 2, full.size() - 4096, size_t(100) }) {
		WriteFile(p, full.substr(0, cut));
		Snapshot s;
		auto r = Read(p, s);
		CHECK(r.status == Status::Corrupt,
			  "cut at " + std::to_string(cut) + ": " +
				StatusToString(r.status));
	}
	return true;
}

/* Flip single bytes all over the file. A read must either fail as Corrupt or
 * return exactly the data that was written: never different data. */
static auto
TestBitFlips() -> bool
{
	const auto p = Path("flip.db");
	RemoveDatabaseFiles(p);
	Gen g(6);
	const auto snap = g.Snap(1500);
	CHECK(Write(p, snap).ok(), "write");
	const auto full = ReadFile(p);
	int corrupt = 0, intact = 0;
	for (int i = 0; i < 400; ++i) {
		auto bad = full;
		const auto pos = g.U(bad.size());
		bad[pos] = static_cast<char>(bad[pos] ^ (1 << g.U(8)));
		WriteFile(p, bad);
		Snapshot s;
		auto r = Read(p, s);
		if (r.ok()) {
			auto d = Diff(snap, s);
			CHECK(d.empty(),
				  "flip at " + std::to_string(pos) +
					" silently returned different data: " + d);
			++intact;
		} else {
			CHECK(r.status == Status::Corrupt || r.status == Status::TooNew,
				  StatusToString(r.status));
			++corrupt;
		}
	}
	std::cout << "    (" << corrupt << " detected as corrupt, " << intact
			  << " harmless flips)\n";
	return true;
}

#ifdef HAVE_FORK
/* Kill a writer process at random points during a big save. After each kill
 * the database must still contain exactly the previous save. */
static auto
TestCrashDuringWrite() -> bool
{
	const auto p = Path("crash.db");
	RemoveDatabaseFiles(p);
	Gen g(7);
	auto previous = g.Snap(3000);
	CHECK(Write(p, previous).ok(), "initial write");

	int killedMidWrite = 0, completed = 0;
	for (int round = 0; round < 25; ++round) {
		auto next = g.Snap(3000 + g.U(3000));
		const auto pid = fork();
		if (pid == 0) {
			auto r = Write(p, next);
			_exit(r.ok() ? 0 : 1);
		}
		// Let it run for a random time, then SIGKILL it
		usleep(static_cast<useconds_t>(g.U(250000)));
		kill(pid, SIGKILL);
		int status = 0;
		waitpid(pid, &status, 0);

		Snapshot s;
		auto r = Read(p, s);
		CHECK(r.ok(),
			  "round " + std::to_string(round) + ": " + r.message);
		if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
			CHECK(Diff(next, s).empty(), "completed write lost");
			previous = next;
			++completed;
		} else {
			// Killed: must be either fully old or fully new, never a mix
			const auto dOld = Diff(previous, s);
			const auto dNew = Diff(next, s);
			CHECK(dOld.empty() || dNew.empty(),
				  "partial write visible: " + dOld);
			if (dNew.empty())
				previous = next;
			++killedMidWrite;
		}
	}
	std::cout << "    (" << killedMidWrite << " writers killed, " << completed
			  << " completed)\n";
	return true;
}
#endif

static auto
TestBackup() -> bool
{
	const auto p = Path("backup-src.db");
	const auto b = Path("backup-dst.db");
	RemoveDatabaseFiles(p);
	RemoveDatabaseFiles(b);
	Gen g(8);
	const auto snap = g.Snap(500);
	CHECK(Write(p, snap).ok(), "write");
	auto r = BackupTo(p, b);
	CHECK(r.ok(), r.message);
	Snapshot s;
	CHECK(Read(b, s).ok(), "read backup");
	CHECK(Diff(snap, s).empty(), Diff(snap, s));
	// overwrite an existing backup
	const auto snap2 = g.Snap(100);
	CHECK(Write(p, snap2).ok(), "write2");
	CHECK(BackupTo(p, b).ok(), "backup2");
	CHECK(Read(b, s).ok(), "read backup2");
	CHECK(Diff(snap2, s).empty(), Diff(snap2, s));
	CHECK(!FileExists(b + ".tmp"), "tmp left behind");
	return true;
}

static auto
TestNativePath() -> bool
{
	// RageFileManager::ResolvePath gives "/K:/..." on Windows
	CHECK(NativePath("/K:/Etterna/Save/x.db") == "K:/Etterna/Save/x.db", "drive");
	CHECK(NativePath("/c:/a") == "c:/a", "lowercase drive");
	CHECK(NativePath("/home/user/x.db") == "/home/user/x.db", "unix");
	CHECK(NativePath("K:/x") == "K:/x", "already native");
	CHECK(NativePath("/") == "/", "root");
	CHECK(NativePath("") == "", "empty");
	CHECK(NativePath("/1:/x") == "/1:/x", "not a drive");
	return true;
}

static auto
TestPerformance() -> bool
{
	const auto p = Path("perf.db");
	RemoveDatabaseFiles(p);
	Gen g(9);
	auto snap = g.Snap(0);
	for (int i = 0; i < 60000; ++i) {
		auto s = g.Score();
		s.chartKey = "X" + std::to_string(i / 3);
		s.modifiers = "1.00xMusic, Overhead, C800"; // realistic sizes
		s.validationKeyBrittle = g.Key('B');
		s.validationKeyWeak = g.Key('W');
		s.uploadedServers = { "https://api.etternaonline.com" };
		snap.scores.push_back(s);
	}
	using clock = std::chrono::steady_clock;
	auto t0 = clock::now();
	CHECK(Write(p, snap).ok(), "first write");
	auto t1 = clock::now();
	CHECK(Write(p, snap).ok(), "rewrite");
	auto t2 = clock::now();
	Snapshot back;
	CHECK(Read(p, back).ok(), "read");
	auto t3 = clock::now();
	CHECK(Diff(snap, back).empty(), "perf data differs");
	auto ms = [](auto a, auto b) {
		return std::chrono::duration_cast<std::chrono::milliseconds>(b - a)
		  .count();
	};
	std::ifstream f(p, std::ios::binary | std::ios::ate);
	std::cout << "    60000 scores: create " << ms(t0, t1) << "ms, rewrite "
			  << ms(t1, t2) << "ms, read " << ms(t2, t3) << "ms, file "
			  << f.tellg() / 1024 << " KiB\n";
	return true;
}

auto
main(int argc, char** argv) -> int
{
	if (argc < 2) {
		std::cerr << "usage: " << argv[0] << " <scratch dir>\n";
		return 100;
	}
	g_dir = argv[1];

	Run("round trip fuzz (200 random profiles)", TestRoundTripFuzz);
	Run("empty profile", TestEmpty);
	Run("diff detects changes", TestDiffDetects);
	Run("missing / garbage files", TestMissingAndGarbage);
	Run("never overwrite a foreign database", TestForeignDatabaseNotClobbered);
	Run("refuse newer schema", TestTooNew);
	Run("truncated file detected", TestTruncated);
	Run("bit flips never return wrong data", TestBitFlips);
#ifdef HAVE_FORK
	Run("crash during write keeps previous save", TestCrashDuringWrite);
#endif
	Run("backup copy", TestBackup);
	Run("native path conversion", TestNativePath);
	Run("performance", TestPerformance);

	std::cout << (g_failures == 0 ? "ALL PASSED" : "FAILURES: ")
			  << (g_failures == 0 ? "" : std::to_string(g_failures))
			  << std::endl;
	return g_failures;
}
