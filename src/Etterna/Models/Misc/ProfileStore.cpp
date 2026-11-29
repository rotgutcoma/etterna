#include "ProfileStore.h"

#include <SQLiteCpp/SQLiteCpp.h>
#include <SQLiteCpp/Backup.h>
#include <sqlite3.h>
#include <ghc/filesystem.hpp>

#include <cmath>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace fs = ghc::filesystem;

namespace ProfileStore {

namespace {

/** Thrown for anything we detect ourselves that makes the file untrustworthy
 * (bad types, missing rows, count mismatches...). */
struct CorruptData : std::runtime_error
{
	using std::runtime_error::runtime_error;
};

const char* const TAP_NOTE_COLUMNS[NUM_TAP_NOTE_SCORES] = {
	"hitmine", "avoidmine", "miss", "w5", "w4", "w3", "w2", "w1"
};
const char* const HOLD_NOTE_COLUMNS[NUM_HOLD_NOTE_SCORES] = { "letgo",
															  "held",
															  "missedhold" };
const char* const SKILLSET_COLUMNS[NUM_SKILLSETS] = {
	"overall",	 "stream",	  "jumpstream", "handstream",
	"stamina",	 "jackspeed", "chordjack",	"technical"
};

/* ---------------------------------------------------------------------- */
/* Schema                                                                 */
/* ---------------------------------------------------------------------- */

auto
ScoresTableSql() -> std::string
{
	std::string s = "CREATE TABLE IF NOT EXISTS scores ("
					"id INTEGER PRIMARY KEY, "
					"chartkey TEXT NOT NULL, "
					"rate_key INTEGER NOT NULL, "
					"scorekey TEXT NOT NULL, "
					"ssr_calc_version INTEGER NOT NULL, "
					"grade TEXT NOT NULL, "
					"wife_score REAL, "
					"wife_points REAL, "
					"ssr_norm_percent REAL, "
					"judge_scale REAL, "
					"no_chord_cohesion INTEGER NOT NULL, "
					"etterna_valid INTEGER NOT NULL, "
					"ds_flag INTEGER NOT NULL, "
					"stage_seed INTEGER NOT NULL, "
					"played_seconds REAL, "
					"max_combo INTEGER NOT NULL, "
					"modifiers TEXT NOT NULL, "
					"machine_guid TEXT NOT NULL, "
					"datetime TEXT NOT NULL, "
					"top_score INTEGER NOT NULL, "
					"wife_version INTEGER NOT NULL, ";
	for (auto* c : TAP_NOTE_COLUMNS)
		s += std::string("tns_") + c + " INTEGER NOT NULL, ";
	for (auto* c : TAP_NOTE_COLUMNS)
		s += std::string("tnsnorm_") + c + " INTEGER NOT NULL, ";
	for (auto* c : HOLD_NOTE_COLUMNS)
		s += std::string("hns_") + c + " INTEGER NOT NULL, ";
	for (auto* c : SKILLSET_COLUMNS)
		s += std::string("ssr_") + c + " REAL, ";
	s += "validation_brittle TEXT NOT NULL, "
		 "validation_weak TEXT NOT NULL)";
	return s;
}

constexpr int SCORE_COLUMN_COUNT = 20 + 2 * NUM_TAP_NOTE_SCORES +
								   NUM_HOLD_NOTE_SCORES + NUM_SKILLSETS + 2;

auto
SchemaStatements() -> std::vector<std::string>
{
	return {
		"CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY NOT NULL, "
		"value)",
		"CREATE TABLE IF NOT EXISTS general (key TEXT PRIMARY KEY NOT NULL, "
		"value)",
		"CREATE TABLE IF NOT EXISTS default_modifiers (game TEXT PRIMARY KEY "
		"NOT NULL, modifiers TEXT NOT NULL)",
		"CREATE TABLE IF NOT EXISTS player_skillsets (skillset INTEGER "
		"PRIMARY KEY NOT NULL, name TEXT NOT NULL, value REAL)",
		"CREATE TABLE IF NOT EXISTS favorites (id INTEGER PRIMARY KEY, "
		"chartkey TEXT NOT NULL)",
		"CREATE TABLE IF NOT EXISTS permamirrors (id INTEGER PRIMARY KEY, "
		"chartkey TEXT NOT NULL)",
		"CREATE TABLE IF NOT EXISTS goals (id INTEGER PRIMARY KEY, "
		"chartkey TEXT NOT NULL, rate REAL, percent REAL, "
		"priority INTEGER NOT NULL, achieved INTEGER NOT NULL, "
		"time_assigned TEXT NOT NULL, time_achieved TEXT NOT NULL, "
		"scorekey TEXT NOT NULL, comment TEXT NOT NULL)",
		"CREATE TABLE IF NOT EXISTS playlists (id INTEGER PRIMARY KEY, "
		"name TEXT NOT NULL)",
		"CREATE TABLE IF NOT EXISTS playlist_charts (playlist_id INTEGER NOT "
		"NULL, position INTEGER NOT NULL, chartkey TEXT NOT NULL, "
		"pack TEXT NOT NULL, song TEXT NOT NULL, difficulty TEXT NOT NULL, "
		"rate REAL, PRIMARY KEY (playlist_id, position))",
		"CREATE TABLE IF NOT EXISTS course_runs (playlist_id INTEGER NOT "
		"NULL, run_index INTEGER NOT NULL, "
		"PRIMARY KEY (playlist_id, run_index))",
		"CREATE TABLE IF NOT EXISTS course_run_scores (playlist_id INTEGER "
		"NOT NULL, run_index INTEGER NOT NULL, position INTEGER NOT NULL, "
		"scorekey TEXT NOT NULL, "
		"PRIMARY KEY (playlist_id, run_index, position))",
		"CREATE TABLE IF NOT EXISTS charts (chartkey TEXT PRIMARY KEY NOT "
		"NULL, pack TEXT NOT NULL, song TEXT NOT NULL, "
		"difficulty TEXT NOT NULL)",
		ScoresTableSql(),
		"CREATE INDEX IF NOT EXISTS scores_by_chart ON scores (chartkey, "
		"rate_key)",
		"CREATE INDEX IF NOT EXISTS scores_by_scorekey ON scores (scorekey)",
		"CREATE TABLE IF NOT EXISTS score_uploads (score_id INTEGER NOT NULL, "
		"position INTEGER NOT NULL, server TEXT NOT NULL, "
		"PRIMARY KEY (score_id, position))",
	};
}

/** Data tables, emptied before every full write. */
const char* const DATA_TABLES[] = {
	"general",		  "default_modifiers", "player_skillsets",
	"favorites",	  "permamirrors",	   "goals",
	"playlists",	  "playlist_charts",   "course_runs",
	"course_run_scores", "charts",		   "scores",
	"score_uploads",
};

/* Row counts stored in meta and re-checked on read. */
const char* const COUNTED_TABLES[] = {
	"favorites",   "permamirrors",		"goals",  "playlists",
	"playlist_charts", "course_runs",	"course_run_scores",
	"charts",	   "scores",			"score_uploads",
	"default_modifiers",
};

/* ---------------------------------------------------------------------- */
/* Typed column access                                                    */
/* ---------------------------------------------------------------------- */

void
BindFloat(SQLite::Statement& st, int idx, float f)
{
	// SQLite turns NaN into NULL anyway; do it explicitly, and read NULL back
	// as NaN so the value survives.
	if (std::isnan(f))
		st.bind(idx);
	else
		st.bind(idx, static_cast<double>(f));
}

auto
ColName(const SQLite::Column& c) -> std::string
{
	const char* n = c.getName();
	return n != nullptr ? n : "?";
}

auto
GetText(const SQLite::Column& c) -> std::string
{
	if (c.getType() != SQLITE_TEXT)
		throw CorruptData("column " + ColName(c) + " is not text");
	return c.getString();
}

auto
GetInt64(const SQLite::Column& c) -> int64_t
{
	if (c.getType() != SQLITE_INTEGER)
		throw CorruptData("column " + ColName(c) + " is not an integer");
	return c.getInt64();
}

auto
GetInt(const SQLite::Column& c) -> int
{
	const auto v = GetInt64(c);
	if (v < (std::numeric_limits<int>::min)() ||
		v > (std::numeric_limits<int>::max)())
		throw CorruptData("column " + ColName(c) + " out of range");
	return static_cast<int>(v);
}

auto
GetBool(const SQLite::Column& c) -> bool
{
	const auto v = GetInt64(c);
	if (v != 0 && v != 1)
		throw CorruptData("column " + ColName(c) + " is not a boolean");
	return v == 1;
}

auto
GetFloat(const SQLite::Column& c) -> float
{
	switch (c.getType()) {
		case SQLITE_NULL:
			return std::numeric_limits<float>::quiet_NaN();
		case SQLITE_FLOAT:
		case SQLITE_INTEGER:
			return static_cast<float>(c.getDouble());
		default:
			throw CorruptData("column " + ColName(c) + " is not a number");
	}
}

/* ---------------------------------------------------------------------- */
/* General data as key/value rows                                         */
/* ---------------------------------------------------------------------- */

/* Visit every general field with a name. Used for both reading and writing
 * so that the two can never disagree on the list of fields. */
template<typename Visitor>
void
VisitGeneral(GeneralRecord& g, Visitor&& v)
{
	v.Text("DisplayName", g.displayName);
	v.Text("LastUsedHighScoreName", g.lastUsedHighScoreName);
	v.Text("Guid", g.guid);
	v.Text("SortOrder", g.sortOrder);
	v.Text("LastDifficulty", g.lastDifficulty);
	v.Text("LastStepsType", g.lastStepsType);
	v.Text("LastSong", g.lastSong);
	v.Int("CurrentCombo", g.currentCombo);
	v.Int("TotalSessions", g.totalSessions);
	v.Int("TotalSessionSeconds", g.totalSessionSeconds);
	v.Int("TotalGameplaySeconds", g.totalGameplaySeconds);
	v.Text("LastPlayedMachineGuid", g.lastPlayedMachineGuid);
	v.Text("LastPlayedDate", g.lastPlayedDate);
	v.Text("LastRankedChartkeyCheck", g.lastRankedChartkeyCheck);
	v.Int("TotalDancePoints", g.totalDancePoints);
	v.Int("NumToasties", g.numToasties);
	v.Int("TotalTapsAndHolds", g.totalTapsAndHolds);
	v.Int("TotalJumps", g.totalJumps);
	v.Int("TotalHolds", g.totalHolds);
	v.Int("TotalRolls", g.totalRolls);
	v.Int("TotalMines", g.totalMines);
	v.Int("TotalHands", g.totalHands);
	v.Int("TotalLifts", g.totalLifts);
	v.Float("PlayerRating", g.playerRating);
	v.Int("NumTotalSongsPlayed", g.numTotalSongsPlayed);
	v.Bool("HasUserTable", g.hasUserTable);
	v.Text("UserTableXml", g.userTableXml);
}

struct GeneralWriter
{
	SQLite::Statement& st;
	void Put(const char* k) { st.bind(1, k); }
	void Done()
	{
		st.exec();
		st.reset();
		st.clearBindings();
	}
	void Text(const char* k, std::string& v)
	{
		Put(k);
		st.bind(2, v);
		Done();
	}
	void Int(const char* k, int& v)
	{
		Put(k);
		st.bind(2, v);
		Done();
	}
	void Bool(const char* k, bool& v)
	{
		Put(k);
		st.bind(2, v ? 1 : 0);
		Done();
	}
	void Float(const char* k, float& v)
	{
		Put(k);
		BindFloat(st, 2, v);
		Done();
	}
};

struct GeneralReader
{
	SQLite::Database& db;
	SQLite::Statement st;
	explicit GeneralReader(SQLite::Database& d)
	  : db(d)
	  , st(d, "SELECT value AS general_value FROM general WHERE key = ?")
	{
	}
	auto Get(const char* k) -> const SQLite::Column
	{
		st.reset();
		st.bind(1, k);
		if (!st.executeStep())
			throw CorruptData(std::string("general data missing ") + k);
		return st.getColumn(0);
	}
	void Text(const char* k, std::string& v) { v = GetText(Get(k)); }
	void Int(const char* k, int& v) { v = GetInt(Get(k)); }
	void Bool(const char* k, bool& v) { v = GetBool(Get(k)); }
	void Float(const char* k, float& v) { v = GetFloat(Get(k)); }
};

/* ---------------------------------------------------------------------- */
/* Opening / validation                                                   */
/* ---------------------------------------------------------------------- */

auto
ClassifySqliteError(int code) -> Status
{
	switch (code & 0xff) {
		case SQLITE_CORRUPT:
		case SQLITE_NOTADB:
		case SQLITE_FORMAT:
		case SQLITE_SCHEMA:
		case SQLITE_MISMATCH:
		case SQLITE_CONSTRAINT:
			return Status::Corrupt;
		default:
			// BUSY, LOCKED, IOERR, CANTOPEN, PERM, READONLY, FULL, NOMEM...
			return Status::Unreadable;
	}
}

auto
PragmaInt(SQLite::Database& db, const char* pragma) -> int64_t
{
	SQLite::Statement st(db, std::string("PRAGMA ") + pragma);
	if (!st.executeStep())
		return 0;
	return st.getColumn(0).getInt64();
}

auto
QuickCheck(SQLite::Database& db) -> std::string
{
	SQLite::Statement st(db, "PRAGMA quick_check");
	std::string out;
	while (st.executeStep()) {
		const auto line = st.getColumn(0).getString();
		if (line == "ok")
			continue;
		if (!out.empty())
			out += "; ";
		out += line;
	}
	return out;
}

auto
TableExists(SQLite::Database& db, const char* name) -> bool
{
	SQLite::Statement st(
	  db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
	st.bind(1, name);
	return st.executeStep();
}

/** Validate an open database. Throws CorruptData, returns TooNew via result.
 */
auto
Validate(SQLite::Database& db, bool runQuickCheck) -> Result
{
	const auto appId = PragmaInt(db, "application_id");
	const auto version = PragmaInt(db, "user_version");
	if (appId != APPLICATION_ID)
		throw CorruptData("not an Etterna profile database (application_id " +
						  std::to_string(appId) + ")");
	if (version > SCHEMA_VERSION)
		return { Status::TooNew,
				 "database schema version " + std::to_string(version) +
				   " is newer than supported version " +
				   std::to_string(SCHEMA_VERSION) };
	if (version < 1)
		throw CorruptData("invalid schema version " +
						  std::to_string(version));
	if (runQuickCheck) {
		const auto qc = QuickCheck(db);
		if (!qc.empty())
			throw CorruptData("quick_check failed: " + qc);
	}
	return {};
}

auto
OpenFlagsForRead() -> int
{
	// READWRITE so SQLite can roll back a hot journal left by a crash during
	// a previous save. Without it, the file can't be read at all.
	return SQLite::OPEN_READWRITE;
}

void
ConfigureConnection(SQLite::Database& db)
{
	db.setBusyTimeout(5000);
	db.exec("PRAGMA journal_mode=DELETE");
	db.exec("PRAGMA synchronous=FULL");
	db.exec("PRAGMA foreign_keys=OFF");
}

void
CheckCount(SQLite::Database& db, const char* table)
{
	SQLite::Statement meta(db, "SELECT value FROM meta WHERE key=?");
	meta.bind(1, std::string("count_") + table);
	if (!meta.executeStep())
		throw CorruptData(std::string("meta count missing for ") + table);
	const auto expected = GetInt64(meta.getColumn(0));
	SQLite::Statement cnt(db, std::string("SELECT COUNT(*) FROM ") + table);
	cnt.executeStep();
	const auto actual = cnt.getColumn(0).getInt64();
	if (expected != actual)
		throw CorruptData(std::string("row count mismatch in ") + table +
						  ": expected " + std::to_string(expected) +
						  ", found " + std::to_string(actual));
}

/* ---------------------------------------------------------------------- */
/* Content hash                                                           */
/* ---------------------------------------------------------------------- */

/* SQLite's quick_check validates the file structure but not the contents of
 * individual cells: a flipped bit inside a score's text or number would go
 * unnoticed. So we also store a 64-bit FNV-1a hash of everything we wrote,
 * and verify it on every read. */
struct Hasher
{
	uint64_t h = 1469598103934665603ULL;
	void Bytes(const void* p, size_t n)
	{
		const auto* b = static_cast<const unsigned char*>(p);
		for (size_t i = 0; i < n; ++i) {
			h ^= b[i];
			h *= 1099511628211ULL;
		}
	}
	void I(int64_t v) { Bytes(&v, sizeof v); }
	void S(const std::string& s)
	{
		I(static_cast<int64_t>(s.size()));
		Bytes(s.data(), s.size());
	}
	void F(float f)
	{
		// normalize the values SQLite can't distinguish (NaN payloads, -0)
		double d = std::isnan(f) ? std::numeric_limits<double>::quiet_NaN()
								 : (f == 0.F ? 0.0 : static_cast<double>(f));
		if (std::isnan(d)) {
			I(0x7ff8000000000000LL);
			return;
		}
		Bytes(&d, sizeof d);
	}
	void B(bool b) { I(b ? 1 : 0); }
};

struct HashVisitor
{
	Hasher& hs;
	void Text(const char*, std::string& v) { hs.S(v); }
	void Int(const char*, int& v) { hs.I(v); }
	void Bool(const char*, bool& v) { hs.B(v); }
	void Float(const char*, float& v) { hs.F(v); }
};

auto
HashSnapshot(const Snapshot& snap) -> uint64_t
{
	Hasher h;
	auto g = snap.general;
	HashVisitor hv{ h };
	VisitGeneral(g, hv);
	for (auto f : g.playerSkillsets)
		h.F(f);
	h.I(static_cast<int64_t>(g.defaultModifiers.size()));
	for (const auto& m : g.defaultModifiers) {
		h.S(m.first);
		h.S(m.second);
	}
	h.I(static_cast<int64_t>(snap.favorites.size()));
	for (const auto& s : snap.favorites)
		h.S(s);
	h.I(static_cast<int64_t>(snap.permaMirrors.size()));
	for (const auto& s : snap.permaMirrors)
		h.S(s);
	h.I(static_cast<int64_t>(snap.goals.size()));
	for (const auto& x : snap.goals) {
		h.S(x.chartKey);
		h.F(x.rate);
		h.F(x.percent);
		h.I(x.priority);
		h.B(x.achieved);
		h.S(x.timeAssigned);
		h.S(x.timeAchieved);
		h.S(x.scoreKey);
		h.S(x.comment);
	}
	h.I(static_cast<int64_t>(snap.playlists.size()));
	for (const auto& p : snap.playlists) {
		h.S(p.name);
		h.I(static_cast<int64_t>(p.charts.size()));
		for (const auto& c : p.charts) {
			h.S(c.chartKey);
			h.S(c.pack);
			h.S(c.song);
			h.S(c.difficulty);
			h.F(c.rate);
		}
		h.I(static_cast<int64_t>(p.courseRuns.size()));
		for (const auto& r : p.courseRuns) {
			h.I(static_cast<int64_t>(r.size()));
			for (const auto& sk : r)
				h.S(sk);
		}
	}
	h.I(static_cast<int64_t>(snap.charts.size()));
	for (const auto& c : snap.charts) {
		h.S(c.chartKey);
		h.S(c.pack);
		h.S(c.song);
		h.S(c.difficulty);
	}
	h.I(static_cast<int64_t>(snap.scores.size()));
	for (const auto& s : snap.scores) {
		h.S(s.chartKey);
		h.I(s.rateKey);
		h.S(s.scoreKey);
		h.I(s.ssrCalcVersion);
		h.S(s.grade);
		h.F(s.wifeScore);
		h.F(s.wifePoints);
		h.F(s.ssrNormPercent);
		h.F(s.judgeScale);
		h.B(s.noChordCohesion);
		h.B(s.etternaValid);
		h.B(s.dsFlag);
		h.I(s.stageSeed);
		h.F(s.playedSeconds);
		h.I(s.maxCombo);
		h.S(s.modifiers);
		h.S(s.machineGuid);
		h.S(s.dateTime);
		h.I(s.topScore);
		h.I(s.wifeVersion);
		for (auto v : s.tapNoteScores)
			h.I(v);
		for (auto v : s.tapNoteScoresNormalized)
			h.I(v);
		for (auto v : s.holdNoteScores)
			h.I(v);
		for (auto v : s.skillsetSSRs)
			h.F(v);
		h.S(s.validationKeyBrittle);
		h.S(s.validationKeyWeak);
		h.I(static_cast<int64_t>(s.uploadedServers.size()));
		for (const auto& sv : s.uploadedServers)
			h.S(sv);
	}
	return h.h;
}

auto
HashToString(uint64_t h) -> std::string
{
	char buf[17];
	static const char* hex = "0123456789abcdef";
	for (int i = 15; i >= 0; --i) {
		buf[i] = hex[h & 0xf];
		h >>= 4;
	}
	buf[16] = 0;
	return buf;
}

/* ---------------------------------------------------------------------- */
/* Reading                                                                */

/* ---------------------------------------------------------------------- */

void
ReadAll(SQLite::Database& db, Snapshot& out)
{
	for (auto* t : COUNTED_TABLES)
		CheckCount(db, t);

	{
		GeneralReader r(db);
		VisitGeneral(out.general, r);
	}
	{
		SQLite::Statement st(
		  db,
		  "SELECT skillset, value FROM player_skillsets ORDER BY skillset");
		int n = 0;
		while (st.executeStep()) {
			const auto idx = GetInt(st.getColumn(0));
			if (idx != n || idx >= NUM_SKILLSETS)
				throw CorruptData("bad player_skillsets rows");
			out.general.playerSkillsets[idx] = GetFloat(st.getColumn(1));
			++n;
		}
		if (n != NUM_SKILLSETS)
			throw CorruptData("bad player_skillsets row count");
	}
	{
		SQLite::Statement st(
		  db, "SELECT game, modifiers FROM default_modifiers ORDER BY game");
		while (st.executeStep())
			out.general.defaultModifiers[GetText(st.getColumn(0))] =
			  GetText(st.getColumn(1));
	}
	{
		SQLite::Statement st(db,
							 "SELECT chartkey FROM favorites ORDER BY id");
		while (st.executeStep())
			out.favorites.push_back(GetText(st.getColumn(0)));
	}
	{
		SQLite::Statement st(db,
							 "SELECT chartkey FROM permamirrors ORDER BY id");
		while (st.executeStep())
			out.permaMirrors.push_back(GetText(st.getColumn(0)));
	}
	{
		SQLite::Statement st(
		  db,
		  "SELECT chartkey, rate, percent, priority, achieved, "
		  "time_assigned, time_achieved, scorekey, comment FROM goals "
		  "ORDER BY id");
		while (st.executeStep()) {
			GoalRecord g;
			g.chartKey = GetText(st.getColumn(0));
			g.rate = GetFloat(st.getColumn(1));
			g.percent = GetFloat(st.getColumn(2));
			g.priority = GetInt(st.getColumn(3));
			g.achieved = GetBool(st.getColumn(4));
			g.timeAssigned = GetText(st.getColumn(5));
			g.timeAchieved = GetText(st.getColumn(6));
			g.scoreKey = GetText(st.getColumn(7));
			g.comment = GetText(st.getColumn(8));
			out.goals.push_back(std::move(g));
		}
	}
	{
		std::map<int64_t, size_t> idToIndex;
		SQLite::Statement st(db, "SELECT id, name FROM playlists ORDER BY id");
		while (st.executeStep()) {
			PlaylistRecord p;
			const auto id = GetInt64(st.getColumn(0));
			p.name = GetText(st.getColumn(1));
			idToIndex[id] = out.playlists.size();
			out.playlists.push_back(std::move(p));
		}
		auto find = [&](int64_t id) -> PlaylistRecord& {
			auto it = idToIndex.find(id);
			if (it == idToIndex.end())
				throw CorruptData("row references a missing playlist");
			return out.playlists[it->second];
		};

		SQLite::Statement ch(
		  db,
		  "SELECT playlist_id, position, chartkey, pack, song, difficulty, "
		  "rate FROM playlist_charts ORDER BY playlist_id, position");
		while (ch.executeStep()) {
			auto& p = find(GetInt64(ch.getColumn(0)));
			if (GetInt64(ch.getColumn(1)) !=
				static_cast<int64_t>(p.charts.size()))
				throw CorruptData("playlist chart positions not contiguous");
			PlaylistChartRecord c;
			c.chartKey = GetText(ch.getColumn(2));
			c.pack = GetText(ch.getColumn(3));
			c.song = GetText(ch.getColumn(4));
			c.difficulty = GetText(ch.getColumn(5));
			c.rate = GetFloat(ch.getColumn(6));
			p.charts.push_back(std::move(c));
		}

		SQLite::Statement runs(db,
							   "SELECT playlist_id, run_index FROM "
							   "course_runs ORDER BY playlist_id, run_index");
		while (runs.executeStep()) {
			auto& p = find(GetInt64(runs.getColumn(0)));
			if (GetInt64(runs.getColumn(1)) !=
				static_cast<int64_t>(p.courseRuns.size()))
				throw CorruptData("course run indices not contiguous");
			p.courseRuns.emplace_back();
		}
		SQLite::Statement rs(
		  db,
		  "SELECT playlist_id, run_index, position, scorekey FROM "
		  "course_run_scores ORDER BY playlist_id, run_index, position");
		while (rs.executeStep()) {
			auto& p = find(GetInt64(rs.getColumn(0)));
			const auto run = GetInt64(rs.getColumn(1));
			if (run < 0 || run >= static_cast<int64_t>(p.courseRuns.size()))
				throw CorruptData("course run score without a run");
			auto& r = p.courseRuns[static_cast<size_t>(run)];
			if (GetInt64(rs.getColumn(2)) != static_cast<int64_t>(r.size()))
				throw CorruptData("course run positions not contiguous");
			r.push_back(GetText(rs.getColumn(3)));
		}
	}
	{
		SQLite::Statement st(
		  db,
		  "SELECT chartkey, pack, song, difficulty FROM charts ORDER BY "
		  "rowid");
		while (st.executeStep()) {
			ChartRecord c;
			c.chartKey = GetText(st.getColumn(0));
			c.pack = GetText(st.getColumn(1));
			c.song = GetText(st.getColumn(2));
			c.difficulty = GetText(st.getColumn(3));
			out.charts.push_back(std::move(c));
		}
	}
	{
		std::map<int64_t, size_t> idToIndex;
		SQLite::Statement st(db, "SELECT * FROM scores ORDER BY id");
		if (st.getColumnCount() != SCORE_COLUMN_COUNT + 1)
			throw CorruptData("unexpected scores table layout");
		while (st.executeStep()) {
			ScoreRecord s;
			int i = 0;
			const auto id = GetInt64(st.getColumn(i++));
			s.chartKey = GetText(st.getColumn(i++));
			s.rateKey = GetInt(st.getColumn(i++));
			s.scoreKey = GetText(st.getColumn(i++));
			s.ssrCalcVersion = GetInt(st.getColumn(i++));
			s.grade = GetText(st.getColumn(i++));
			s.wifeScore = GetFloat(st.getColumn(i++));
			s.wifePoints = GetFloat(st.getColumn(i++));
			s.ssrNormPercent = GetFloat(st.getColumn(i++));
			s.judgeScale = GetFloat(st.getColumn(i++));
			s.noChordCohesion = GetBool(st.getColumn(i++));
			s.etternaValid = GetBool(st.getColumn(i++));
			s.dsFlag = GetBool(st.getColumn(i++));
			s.stageSeed = GetInt(st.getColumn(i++));
			s.playedSeconds = GetFloat(st.getColumn(i++));
			s.maxCombo = GetInt64(st.getColumn(i++));
			s.modifiers = GetText(st.getColumn(i++));
			s.machineGuid = GetText(st.getColumn(i++));
			s.dateTime = GetText(st.getColumn(i++));
			s.topScore = GetInt(st.getColumn(i++));
			s.wifeVersion = GetInt(st.getColumn(i++));
			for (auto& v : s.tapNoteScores)
				v = GetInt(st.getColumn(i++));
			for (auto& v : s.tapNoteScoresNormalized)
				v = GetInt(st.getColumn(i++));
			for (auto& v : s.holdNoteScores)
				v = GetInt(st.getColumn(i++));
			for (auto& v : s.skillsetSSRs)
				v = GetFloat(st.getColumn(i++));
			s.validationKeyBrittle = GetText(st.getColumn(i++));
			s.validationKeyWeak = GetText(st.getColumn(i++));
			idToIndex[id] = out.scores.size();
			out.scores.push_back(std::move(s));
		}

		SQLite::Statement up(db,
							 "SELECT score_id, position, server FROM "
							 "score_uploads ORDER BY score_id, position");
		while (up.executeStep()) {
			auto it = idToIndex.find(GetInt64(up.getColumn(0)));
			if (it == idToIndex.end())
				throw CorruptData("upload row references a missing score");
			auto& s = out.scores[it->second];
			if (GetInt64(up.getColumn(1)) !=
				static_cast<int64_t>(s.uploadedServers.size()))
				throw CorruptData("upload positions not contiguous");
			s.uploadedServers.push_back(GetText(up.getColumn(2)));
		}
	}

	SQLite::Statement hq(db, "SELECT value FROM meta WHERE key='content_hash'");
	if (!hq.executeStep())
		throw CorruptData("content hash missing");
	const auto stored = GetText(hq.getColumn(0));
	const auto actual = HashToString(HashSnapshot(out));
	if (stored != actual)
		throw CorruptData("content hash mismatch (stored " + stored +
						  ", computed " + actual + ")");
}

/* ---------------------------------------------------------------------- */
/* Writing                                                                */
/* ---------------------------------------------------------------------- */

void
WriteAll(SQLite::Database& db, const Snapshot& snap)
{
	for (const auto& s : SchemaStatements())
		db.exec(s);
	for (auto* t : DATA_TABLES)
		db.exec(std::string("DELETE FROM ") + t);
	db.exec("DELETE FROM meta");

	{
		SQLite::Statement st(db,
							 "INSERT INTO general (key, value) VALUES (?, ?)");
		GeneralWriter w{ st };
		auto g = snap.general; // VisitGeneral takes a mutable ref
		VisitGeneral(g, w);
	}
	{
		SQLite::Statement st(db,
							 "INSERT INTO player_skillsets (skillset, name, "
							 "value) VALUES (?, ?, ?)");
		for (int i = 0; i < NUM_SKILLSETS; ++i) {
			st.bind(1, i);
			st.bind(2, SKILLSET_COLUMNS[i]);
			BindFloat(st, 3, snap.general.playerSkillsets[i]);
			st.exec();
			st.reset();
		}
	}
	{
		SQLite::Statement st(db,
							 "INSERT INTO default_modifiers (game, modifiers) "
							 "VALUES (?, ?)");
		for (const auto& m : snap.general.defaultModifiers) {
			st.bind(1, m.first);
			st.bind(2, m.second);
			st.exec();
			st.reset();
		}
	}
	{
		SQLite::Statement st(db, "INSERT INTO favorites (chartkey) VALUES (?)");
		for (const auto& f : snap.favorites) {
			st.bind(1, f);
			st.exec();
			st.reset();
		}
	}
	{
		SQLite::Statement st(db,
							 "INSERT INTO permamirrors (chartkey) VALUES (?)");
		for (const auto& f : snap.permaMirrors) {
			st.bind(1, f);
			st.exec();
			st.reset();
		}
	}
	{
		SQLite::Statement st(
		  db,
		  "INSERT INTO goals (chartkey, rate, percent, priority, achieved, "
		  "time_assigned, time_achieved, scorekey, comment) VALUES "
		  "(?, ?, ?, ?, ?, ?, ?, ?, ?)");
		for (const auto& g : snap.goals) {
			st.bind(1, g.chartKey);
			BindFloat(st, 2, g.rate);
			BindFloat(st, 3, g.percent);
			st.bind(4, g.priority);
			st.bind(5, g.achieved ? 1 : 0);
			st.bind(6, g.timeAssigned);
			st.bind(7, g.timeAchieved);
			st.bind(8, g.scoreKey);
			st.bind(9, g.comment);
			st.exec();
			st.reset();
		}
	}
	{
		SQLite::Statement pl(db, "INSERT INTO playlists (id, name) VALUES (?, ?)");
		SQLite::Statement ch(
		  db,
		  "INSERT INTO playlist_charts (playlist_id, position, chartkey, "
		  "pack, song, difficulty, rate) VALUES (?, ?, ?, ?, ?, ?, ?)");
		SQLite::Statement run(
		  db, "INSERT INTO course_runs (playlist_id, run_index) VALUES (?, ?)");
		SQLite::Statement rs(db,
							 "INSERT INTO course_run_scores (playlist_id, "
							 "run_index, position, scorekey) VALUES "
							 "(?, ?, ?, ?)");
		int64_t id = 0;
		for (const auto& p : snap.playlists) {
			++id;
			pl.bind(1, id);
			pl.bind(2, p.name);
			pl.exec();
			pl.reset();
			int64_t pos = 0;
			for (const auto& c : p.charts) {
				ch.bind(1, id);
				ch.bind(2, pos++);
				ch.bind(3, c.chartKey);
				ch.bind(4, c.pack);
				ch.bind(5, c.song);
				ch.bind(6, c.difficulty);
				BindFloat(ch, 7, c.rate);
				ch.exec();
				ch.reset();
			}
			int64_t runIdx = 0;
			for (const auto& r : p.courseRuns) {
				run.bind(1, id);
				run.bind(2, runIdx);
				run.exec();
				run.reset();
				int64_t rpos = 0;
				for (const auto& sk : r) {
					rs.bind(1, id);
					rs.bind(2, runIdx);
					rs.bind(3, rpos++);
					rs.bind(4, sk);
					rs.exec();
					rs.reset();
				}
				++runIdx;
			}
		}
	}
	{
		SQLite::Statement st(db,
							 "INSERT INTO charts (chartkey, pack, song, "
							 "difficulty) VALUES (?, ?, ?, ?)");
		for (const auto& c : snap.charts) {
			st.bind(1, c.chartKey);
			st.bind(2, c.pack);
			st.bind(3, c.song);
			st.bind(4, c.difficulty);
			st.exec();
			st.reset();
		}
	}
	{
		std::string sql = "INSERT INTO scores VALUES (?";
		for (int i = 0; i < SCORE_COLUMN_COUNT; ++i)
			sql += ", ?";
		sql += ")";
		SQLite::Statement st(db, sql);
		SQLite::Statement up(db,
							 "INSERT INTO score_uploads (score_id, position, "
							 "server) VALUES (?, ?, ?)");
		int64_t id = 0;
		for (const auto& s : snap.scores) {
			++id;
			int i = 1;
			st.bind(i++, id);
			st.bind(i++, s.chartKey);
			st.bind(i++, s.rateKey);
			st.bind(i++, s.scoreKey);
			st.bind(i++, s.ssrCalcVersion);
			st.bind(i++, s.grade);
			BindFloat(st, i++, s.wifeScore);
			BindFloat(st, i++, s.wifePoints);
			BindFloat(st, i++, s.ssrNormPercent);
			BindFloat(st, i++, s.judgeScale);
			st.bind(i++, s.noChordCohesion ? 1 : 0);
			st.bind(i++, s.etternaValid ? 1 : 0);
			st.bind(i++, s.dsFlag ? 1 : 0);
			st.bind(i++, s.stageSeed);
			BindFloat(st, i++, s.playedSeconds);
			st.bind(i++, s.maxCombo);
			st.bind(i++, s.modifiers);
			st.bind(i++, s.machineGuid);
			st.bind(i++, s.dateTime);
			st.bind(i++, s.topScore);
			st.bind(i++, s.wifeVersion);
			for (auto v : s.tapNoteScores)
				st.bind(i++, v);
			for (auto v : s.tapNoteScoresNormalized)
				st.bind(i++, v);
			for (auto v : s.holdNoteScores)
				st.bind(i++, v);
			for (auto v : s.skillsetSSRs)
				BindFloat(st, i++, v);
			st.bind(i++, s.validationKeyBrittle);
			st.bind(i++, s.validationKeyWeak);
			st.exec();
			st.reset();

			int64_t pos = 0;
			for (const auto& server : s.uploadedServers) {
				up.bind(1, id);
				up.bind(2, pos++);
				up.bind(3, server);
				up.exec();
				up.reset();
			}
		}
	}

	// Row counts, re-checked on every read to catch truncated/damaged tables
	{
		SQLite::Statement st(db, "INSERT INTO meta (key, value) VALUES (?, ?)");
		auto put = [&](const std::string& k, int64_t v) {
			st.bind(1, k);
			st.bind(2, v);
			st.exec();
			st.reset();
		};
		put("schema_version", SCHEMA_VERSION);
		st.bind(1, "content_hash");
		st.bind(2, HashToString(HashSnapshot(snap)));
		st.exec();
		st.reset();
		for (auto* t : COUNTED_TABLES) {
			SQLite::Statement cnt(db,
								  std::string("SELECT COUNT(*) FROM ") + t);
			cnt.executeStep();
			put(std::string("count_") + t, cnt.getColumn(0).getInt64());
		}
	}

	db.exec("PRAGMA application_id=" + std::to_string(APPLICATION_ID));
	db.exec("PRAGMA user_version=" + std::to_string(SCHEMA_VERSION));
}

/* ---------------------------------------------------------------------- */
/* Comparison helpers                                                     */
/* ---------------------------------------------------------------------- */

auto
SameFloat(float a, float b) -> bool
{
	return a == b || (std::isnan(a) && std::isnan(b));
}

struct Differ
{
	std::string where;
	std::string out;
	auto Done() const -> bool { return !out.empty(); }
	template<typename T>
	void Eq(const char* name, const T& a, const T& b)
	{
		if (Done() || a == b)
			return;
		std::ostringstream ss;
		ss << where << name << ": '" << a << "' != '" << b << "'";
		out = ss.str();
	}
	void F(const char* name, float a, float b)
	{
		if (Done() || SameFloat(a, b))
			return;
		std::ostringstream ss;
		ss.precision(9);
		ss << where << name << ": " << a << " != " << b;
		out = ss.str();
	}
	void Strs(const char* name,
			  const std::vector<std::string>& a,
			  const std::vector<std::string>& b)
	{
		if (Done())
			return;
		Eq((std::string(name) + ".size").c_str(), a.size(), b.size());
		for (size_t i = 0; i < a.size() && i < b.size(); ++i)
			Eq((std::string(name) + "[" + std::to_string(i) + "]").c_str(),
			   a[i],
			   b[i]);
	}
};

void
DiffScore(Differ& d, const ScoreRecord& a, const ScoreRecord& b)
{
	d.Eq("chartKey", a.chartKey, b.chartKey);
	d.Eq("rateKey", a.rateKey, b.rateKey);
	d.Eq("scoreKey", a.scoreKey, b.scoreKey);
	d.Eq("ssrCalcVersion", a.ssrCalcVersion, b.ssrCalcVersion);
	d.Eq("grade", a.grade, b.grade);
	d.F("wifeScore", a.wifeScore, b.wifeScore);
	d.F("wifePoints", a.wifePoints, b.wifePoints);
	d.F("ssrNormPercent", a.ssrNormPercent, b.ssrNormPercent);
	d.F("judgeScale", a.judgeScale, b.judgeScale);
	d.Eq("noChordCohesion", a.noChordCohesion, b.noChordCohesion);
	d.Eq("etternaValid", a.etternaValid, b.etternaValid);
	d.Eq("dsFlag", a.dsFlag, b.dsFlag);
	d.Eq("stageSeed", a.stageSeed, b.stageSeed);
	d.F("playedSeconds", a.playedSeconds, b.playedSeconds);
	d.Eq("maxCombo", a.maxCombo, b.maxCombo);
	d.Eq("modifiers", a.modifiers, b.modifiers);
	d.Eq("machineGuid", a.machineGuid, b.machineGuid);
	d.Eq("dateTime", a.dateTime, b.dateTime);
	d.Eq("topScore", a.topScore, b.topScore);
	d.Eq("wifeVersion", a.wifeVersion, b.wifeVersion);
	for (int i = 0; i < NUM_TAP_NOTE_SCORES; ++i) {
		d.Eq(TAP_NOTE_COLUMNS[i], a.tapNoteScores[i], b.tapNoteScores[i]);
		d.Eq(TAP_NOTE_COLUMNS[i],
			 a.tapNoteScoresNormalized[i],
			 b.tapNoteScoresNormalized[i]);
	}
	for (int i = 0; i < NUM_HOLD_NOTE_SCORES; ++i)
		d.Eq(HOLD_NOTE_COLUMNS[i], a.holdNoteScores[i], b.holdNoteScores[i]);
	for (int i = 0; i < NUM_SKILLSETS; ++i)
		d.F(SKILLSET_COLUMNS[i], a.skillsetSSRs[i], b.skillsetSSRs[i]);
	d.Eq("validationKeyBrittle", a.validationKeyBrittle, b.validationKeyBrittle);
	d.Eq("validationKeyWeak", a.validationKeyWeak, b.validationKeyWeak);
	d.Strs("uploadedServers", a.uploadedServers, b.uploadedServers);
}

void
DiffGeneral(Differ& d, const GeneralRecord& a, const GeneralRecord& b)
{
	d.Eq("displayName", a.displayName, b.displayName);
	d.Eq("lastUsedHighScoreName", a.lastUsedHighScoreName, b.lastUsedHighScoreName);
	d.Eq("guid", a.guid, b.guid);
	d.Eq("sortOrder", a.sortOrder, b.sortOrder);
	d.Eq("lastDifficulty", a.lastDifficulty, b.lastDifficulty);
	d.Eq("lastStepsType", a.lastStepsType, b.lastStepsType);
	d.Eq("lastSong", a.lastSong, b.lastSong);
	d.Eq("currentCombo", a.currentCombo, b.currentCombo);
	d.Eq("totalSessions", a.totalSessions, b.totalSessions);
	d.Eq("totalSessionSeconds", a.totalSessionSeconds, b.totalSessionSeconds);
	d.Eq("totalGameplaySeconds", a.totalGameplaySeconds, b.totalGameplaySeconds);
	d.Eq("lastPlayedMachineGuid", a.lastPlayedMachineGuid, b.lastPlayedMachineGuid);
	d.Eq("lastPlayedDate", a.lastPlayedDate, b.lastPlayedDate);
	d.Eq("lastRankedChartkeyCheck",
		 a.lastRankedChartkeyCheck,
		 b.lastRankedChartkeyCheck);
	d.Eq("totalDancePoints", a.totalDancePoints, b.totalDancePoints);
	d.Eq("numToasties", a.numToasties, b.numToasties);
	d.Eq("totalTapsAndHolds", a.totalTapsAndHolds, b.totalTapsAndHolds);
	d.Eq("totalJumps", a.totalJumps, b.totalJumps);
	d.Eq("totalHolds", a.totalHolds, b.totalHolds);
	d.Eq("totalRolls", a.totalRolls, b.totalRolls);
	d.Eq("totalMines", a.totalMines, b.totalMines);
	d.Eq("totalHands", a.totalHands, b.totalHands);
	d.Eq("totalLifts", a.totalLifts, b.totalLifts);
	d.F("playerRating", a.playerRating, b.playerRating);
	d.Eq("numTotalSongsPlayed", a.numTotalSongsPlayed, b.numTotalSongsPlayed);
	for (int i = 0; i < NUM_SKILLSETS; ++i)
		d.F(SKILLSET_COLUMNS[i], a.playerSkillsets[i], b.playerSkillsets[i]);
	d.Eq("defaultModifiers.size",
		 a.defaultModifiers.size(),
		 b.defaultModifiers.size());
	if (!d.Done() && a.defaultModifiers != b.defaultModifiers)
		d.out = d.where + "defaultModifiers differ";
	d.Eq("hasUserTable", a.hasUserTable, b.hasUserTable);
	d.Eq("userTableXml", a.userTableXml, b.userTableXml);
}

} // namespace

/* ---------------------------------------------------------------------- */
/* Public API                                                             */
/* ---------------------------------------------------------------------- */

auto
StatusToString(Status s) -> const char*
{
	switch (s) {
		case Status::Ok:
			return "ok";
		case Status::Missing:
			return "missing";
		case Status::Unreadable:
			return "unreadable";
		case Status::Corrupt:
			return "corrupt";
		case Status::TooNew:
			return "written by a newer version";
		case Status::WriteFailed:
			return "write failed";
	}
	return "?";
}

auto
Read(const std::string& rawPath, Snapshot& out) -> Result
{
	const auto path = NativePath(rawPath);
	out = Snapshot();
	if (!FileExists(path))
		return { Status::Missing, "file does not exist" };
	try {
		SQLite::Database db(path, OpenFlagsForRead());
		ConfigureConnection(db);
		auto v = Validate(db, true);
		if (!v.ok())
			return v;
		// One read transaction so we see a single consistent state
		db.exec("BEGIN");
		ReadAll(db, out);
		db.exec("COMMIT");
		return {};
	} catch (CorruptData& e) {
		out = Snapshot();
		return { Status::Corrupt, e.what() };
	} catch (SQLite::Exception& e) {
		out = Snapshot();
		return { ClassifySqliteError(e.getErrorCode()), e.what() };
	} catch (std::exception& e) {
		out = Snapshot();
		return { Status::Unreadable, e.what() };
	}
}

auto
Write(const std::string& rawPath, const Snapshot& snap) -> Result
{
	const auto path = NativePath(rawPath);
	try {
		const auto existed = FileExists(path);
		SQLite::Database db(path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
		ConfigureConnection(db);

		if (existed) {
			// Never clobber something we don't understand
			const auto appId = PragmaInt(db, "application_id");
			const auto version = PragmaInt(db, "user_version");
			const auto hasTables = TableExists(db, "meta");
			if (version > SCHEMA_VERSION)
				return { Status::TooNew,
						 "refusing to overwrite a database with newer schema " +
						   std::to_string(version) };
			if (hasTables && appId != APPLICATION_ID)
				return { Status::WriteFailed,
						 "refusing to overwrite a database that is not an "
						 "Etterna profile" };
		}

		SQLite::Transaction tx(db, SQLite::TransactionBehavior::IMMEDIATE);
		WriteAll(db, snap);
		tx.commit();
		return {};
	} catch (std::exception& e) {
		// The transaction (if started) was rolled back by its destructor
		return { Status::WriteFailed, e.what() };
	}
}

auto
Check(const std::string& rawPath) -> Result
{
	const auto path = NativePath(rawPath);
	if (!FileExists(path))
		return { Status::Missing, "file does not exist" };
	try {
		SQLite::Database db(path, OpenFlagsForRead());
		ConfigureConnection(db);
		auto v = Validate(db, true);
		if (!v.ok())
			return v;
		for (auto* t : COUNTED_TABLES)
			CheckCount(db, t);
		return {};
	} catch (CorruptData& e) {
		return { Status::Corrupt, e.what() };
	} catch (SQLite::Exception& e) {
		return { ClassifySqliteError(e.getErrorCode()), e.what() };
	} catch (std::exception& e) {
		return { Status::Unreadable, e.what() };
	}
}

auto
CountScores(const std::string& rawPath) -> int64_t
{
	const auto path = NativePath(rawPath);
	if (!FileExists(path))
		return -1;
	try {
		SQLite::Database db(path, OpenFlagsForRead());
		db.setBusyTimeout(5000);
		if (!Validate(db, false).ok())
			return -1;
		SQLite::Statement st(db, "SELECT COUNT(*) FROM scores");
		st.executeStep();
		return st.getColumn(0).getInt64();
	} catch (std::exception&) {
		return -1;
	}
}

auto
BackupTo(const std::string& rawFrom, const std::string& rawTo) -> Result
{
	const auto from = NativePath(rawFrom);
	const auto to = NativePath(rawTo);
	const auto tmp = to + ".tmp";
	try {
		RemoveDatabaseFiles(tmp);
		{
			SQLite::Database src(from, OpenFlagsForRead());
			src.setBusyTimeout(5000);
			SQLite::Database dst(tmp,
								 SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
			dst.exec("PRAGMA journal_mode=DELETE");
			dst.exec("PRAGMA synchronous=FULL");
			SQLite::Backup backup(dst, src);
			const auto rc = backup.executeStep(-1);
			if (rc != SQLITE_DONE)
				return { Status::WriteFailed,
						 "backup did not complete (" + std::to_string(rc) +
						   ")" };
		}
		auto check = Check(tmp);
		if (!check.ok()) {
			RemoveDatabaseFiles(tmp);
			return { Status::WriteFailed,
					 std::string("backup copy failed verification: ") +
					   check.message };
		}
		if (!RenameFile(tmp, to)) {
			RemoveDatabaseFiles(tmp);
			return { Status::WriteFailed, "could not rename backup into place" };
		}
		return {};
	} catch (std::exception& e) {
		RemoveDatabaseFiles(tmp);
		return { Status::WriteFailed, e.what() };
	}
}

auto
Diff(const ScoreRecord& a, const ScoreRecord& b) -> std::string
{
	Differ d;
	d.where = "score " + a.scoreKey + ": ";
	DiffScore(d, a, b);
	return d.out;
}

auto
Diff(const GeneralRecord& a, const GeneralRecord& b) -> std::string
{
	Differ d;
	d.where = "general: ";
	DiffGeneral(d, a, b);
	return d.out;
}

auto
Diff(const Snapshot& a, const Snapshot& b) -> std::string
{
	Differ d;
	DiffGeneral(d, a.general, b.general);
	if (d.Done())
		return "general: " + d.out;
	d.Strs("favorites", a.favorites, b.favorites);
	d.Strs("permaMirrors", a.permaMirrors, b.permaMirrors);
	d.Eq("goals.size", a.goals.size(), b.goals.size());
	for (size_t i = 0; !d.Done() && i < a.goals.size(); ++i) {
		const auto& x = a.goals[i];
		const auto& y = b.goals[i];
		d.where = "goal " + std::to_string(i) + ": ";
		d.Eq("chartKey", x.chartKey, y.chartKey);
		d.F("rate", x.rate, y.rate);
		d.F("percent", x.percent, y.percent);
		d.Eq("priority", x.priority, y.priority);
		d.Eq("achieved", x.achieved, y.achieved);
		d.Eq("timeAssigned", x.timeAssigned, y.timeAssigned);
		d.Eq("timeAchieved", x.timeAchieved, y.timeAchieved);
		d.Eq("scoreKey", x.scoreKey, y.scoreKey);
		d.Eq("comment", x.comment, y.comment);
	}
	d.where = "";
	d.Eq("playlists.size", a.playlists.size(), b.playlists.size());
	for (size_t i = 0; !d.Done() && i < a.playlists.size(); ++i) {
		const auto& x = a.playlists[i];
		const auto& y = b.playlists[i];
		d.where = "playlist '" + x.name + "': ";
		d.Eq("name", x.name, y.name);
		d.Eq("charts.size", x.charts.size(), y.charts.size());
		for (size_t j = 0; !d.Done() && j < x.charts.size(); ++j) {
			d.Eq("chartKey", x.charts[j].chartKey, y.charts[j].chartKey);
			d.Eq("pack", x.charts[j].pack, y.charts[j].pack);
			d.Eq("song", x.charts[j].song, y.charts[j].song);
			d.Eq("difficulty", x.charts[j].difficulty, y.charts[j].difficulty);
			d.F("rate", x.charts[j].rate, y.charts[j].rate);
		}
		d.Eq("courseRuns.size", x.courseRuns.size(), y.courseRuns.size());
		for (size_t j = 0; !d.Done() && j < x.courseRuns.size(); ++j)
			d.Strs("courseRun", x.courseRuns[j], y.courseRuns[j]);
	}
	d.where = "";
	d.Eq("charts.size", a.charts.size(), b.charts.size());
	for (size_t i = 0; !d.Done() && i < a.charts.size(); ++i) {
		d.where = "chart " + a.charts[i].chartKey + ": ";
		d.Eq("chartKey", a.charts[i].chartKey, b.charts[i].chartKey);
		d.Eq("pack", a.charts[i].pack, b.charts[i].pack);
		d.Eq("song", a.charts[i].song, b.charts[i].song);
		d.Eq("difficulty", a.charts[i].difficulty, b.charts[i].difficulty);
	}
	d.where = "";
	d.Eq("scores.size", a.scores.size(), b.scores.size());
	for (size_t i = 0; !d.Done() && i < a.scores.size(); ++i) {
		d.where = "score #" + std::to_string(i) + " (" + a.scores[i].scoreKey +
				  "): ";
		DiffScore(d, a.scores[i], b.scores[i]);
	}
	return d.out;
}

auto
NativePath(const std::string& path) -> std::string
{
	// RageFileManager::ResolvePath always returns a path starting with '/',
	// which on Windows gives "/C:/...". SQLite happens to accept that, but
	// the filesystem library (and Windows) does not.
	if (path.size() >= 3 && path[0] == '/' &&
		((path[1] >= 'A' && path[1] <= 'Z') ||
		 (path[1] >= 'a' && path[1] <= 'z')) &&
		path[2] == ':')
		return path.substr(1);
	return path;
}

auto
FileExists(const std::string& rawPath) -> bool
{
	const auto path = NativePath(rawPath);
	std::error_code ec;
	return fs::is_regular_file(fs::u8path(path), ec);
}

auto
RemoveFile(const std::string& rawPath) -> bool
{
	const auto path = NativePath(rawPath);
	std::error_code ec;
	fs::remove(fs::u8path(path), ec);
	return !ec;
}

auto
RenameFile(const std::string& rawFrom, const std::string& rawTo) -> bool
{
	const auto from = NativePath(rawFrom);
	const auto to = NativePath(rawTo);
	std::error_code ec;
	fs::rename(fs::u8path(from), fs::u8path(to), ec);
	return !ec;
}

void
RemoveDatabaseFiles(const std::string& rawPath)
{
	const auto path = NativePath(rawPath);
	RemoveFile(path);
	RemoveFile(path + "-journal");
	RemoveFile(path + "-wal");
	RemoveFile(path + "-shm");
}

} // namespace ProfileStore
