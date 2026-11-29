#ifndef PROFILE_STORE_H
#define PROFILE_STORE_H

/*
 * ProfileStore: the on-disk SQLite representation of an Etterna profile.
 *
 * This layer is intentionally independent of the rest of the game. It only
 * knows about plain records (strings, ints, floats) and how to move them in
 * and out of a SQLite database file. Converting between these records and the
 * game's objects (Profile, HighScore, ScoreManager...) is done in DBProfile.
 *
 * Keeping it standalone means it can be unit tested on its own (see
 * src/tests/ProfileStoreTest.cpp), without booting the engine.
 *
 * Safety properties:
 *  - Every write happens inside a single SQLite transaction with
 *    synchronous=FULL, so a crash or power loss in the middle of a save leaves
 *    the previous save intact (SQLite rolls the journal back on next open).
 *  - Reading never modifies the data (beyond SQLite's own hot journal
 *    rollback), and validates the file (quick_check + schema version) before
 *    trusting anything in it.
 *  - Databases written by a NEWER schema version are refused, so an old game
 *    build never overwrites data it does not understand.
 */

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ProfileStore {

/** Bump when the schema changes, and add a migration step in
 * ProfileStore.cpp (MigrateSchema). Never reuse a number. */
constexpr int SCHEMA_VERSION = 1;

/** Application id stored in the SQLite header so we can tell our files apart
 * from random .db files ("ETTP"). */
constexpr int32_t APPLICATION_ID = 0x45545450;

/* Number of entries in each fixed-size array below. These mirror the game
 * enums; DBProfile static_asserts that they still match. */
constexpr int NUM_TAP_NOTE_SCORES = 8; // HitMine AvoidMine Miss W5 W4 W3 W2 W1
constexpr int NUM_HOLD_NOTE_SCORES = 3; // LetGo Held Missed
constexpr int NUM_SKILLSETS = 8; // Overall Stream JS HS Stam JackSpeed CJ Tech

struct ScoreRecord
{
	std::string chartKey;
	int rateKey = 0; // music rate * 10000, see ScoresForChart::RateToKey
	std::string scoreKey;

	int ssrCalcVersion = 0;
	std::string grade;
	float wifeScore = 0.F;
	float wifePoints = 0.F;
	float ssrNormPercent = 0.F;
	float judgeScale = 0.F;
	bool noChordCohesion = false;
	bool etternaValid = true;
	bool dsFlag = false;
	int stageSeed = 0;
	float playedSeconds = 0.F;
	int64_t maxCombo = 0;
	std::string modifiers;
	std::string machineGuid;
	std::string dateTime;
	int topScore = 0;
	int wifeVersion = 0;

	int tapNoteScores[NUM_TAP_NOTE_SCORES]{};
	int tapNoteScoresNormalized[NUM_TAP_NOTE_SCORES]{};
	int holdNoteScores[NUM_HOLD_NOTE_SCORES]{};
	float skillsetSSRs[NUM_SKILLSETS]{};
	std::string validationKeyBrittle;
	std::string validationKeyWeak;

	std::vector<std::string> uploadedServers;
};

/** Per chart "last seen" info, saved alongside the scores of that chart. */
struct ChartRecord
{
	std::string chartKey;
	std::string pack;
	std::string song;
	std::string difficulty;
};

struct GoalRecord
{
	std::string chartKey;
	float rate = 1.F;
	float percent = .93F;
	int priority = 1;
	bool achieved = false;
	std::string timeAssigned;
	std::string timeAchieved;
	std::string scoreKey;
	std::string comment;
};

struct PlaylistChartRecord
{
	std::string chartKey;
	std::string pack;
	std::string song;
	std::string difficulty;
	float rate = 1.F;
};

struct PlaylistRecord
{
	std::string name;
	std::vector<PlaylistChartRecord> charts;
	std::vector<std::vector<std::string>> courseRuns;
};

struct GeneralRecord
{
	std::string displayName;
	std::string lastUsedHighScoreName;
	std::string guid;
	std::string sortOrder;
	std::string lastDifficulty;
	std::string lastStepsType;
	std::string lastSong;
	int currentCombo = 0;
	int totalSessions = 0;
	int totalSessionSeconds = 0;
	int totalGameplaySeconds = 0;
	std::string lastPlayedMachineGuid;
	std::string lastPlayedDate;
	std::string lastRankedChartkeyCheck;
	int totalDancePoints = 0;
	int numToasties = 0;
	int totalTapsAndHolds = 0;
	int totalJumps = 0;
	int totalHolds = 0;
	int totalRolls = 0;
	int totalMines = 0;
	int totalHands = 0;
	int totalLifts = 0;
	float playerRating = 0.F;
	int numTotalSongsPlayed = 0;
	float playerSkillsets[NUM_SKILLSETS]{};
	std::map<std::string, std::string> defaultModifiers;
	bool hasUserTable = false;
	/** The Lua UserTable, serialized with the same XML encoding that
	 * Etterna.xml has always used for it. */
	std::string userTableXml;
};

/** Everything that is persisted for a profile. */
struct Snapshot
{
	GeneralRecord general;
	std::vector<std::string> favorites;
	std::vector<std::string> permaMirrors;
	std::vector<GoalRecord> goals;
	std::vector<PlaylistRecord> playlists;
	std::vector<ChartRecord> charts;
	std::vector<ScoreRecord> scores;
};

enum class Status
{
	Ok,
	/** The file does not exist. */
	Missing,
	/** The file exists but could not be opened or read (permissions, locked,
	 * I/O error...). The file may well be fine; do not touch it. */
	Unreadable,
	/** The file is damaged, is not an Etterna profile database, or contains
	 * invalid data. */
	Corrupt,
	/** The file was written by a newer version of the game. */
	TooNew,
	/** A write failed; the database on disk is unchanged. */
	WriteFailed,
};

auto
StatusToString(Status s) -> const char*;

struct Result
{
	Status status = Status::Ok;
	std::string message;
	[[nodiscard]] auto ok() const -> bool { return status == Status::Ok; }
};

/** Read a whole profile database. `path` is a real filesystem path. */
auto
Read(const std::string& path, Snapshot& out) -> Result;

/** Atomically replace the contents of the profile database at `path` with
 * `snap` (creating the file if needed). Either the whole snapshot is written
 * or nothing changes. */
auto
Write(const std::string& path, const Snapshot& snap) -> Result;

/** Cheap check of an existing database: opens it, runs quick_check and
 * validates the schema version. */
auto
Check(const std::string& path) -> Result;

/** Number of score rows in an existing, valid database (or -1). */
auto
CountScores(const std::string& path) -> int64_t;

/** Make a consistent copy of the database at `from` into `to`, using
 * SQLite's online backup API (safe even if a hot journal exists). The copy
 * is written to `to + ".tmp"` first and then renamed over `to`. */
auto
BackupTo(const std::string& from, const std::string& to) -> Result;

/** Field by field comparison. Returns an empty string when equal, otherwise a
 * description of the first difference found. Floats compare equal when they
 * are == or both NaN. */
auto
Diff(const Snapshot& a, const Snapshot& b) -> std::string;
auto
Diff(const ScoreRecord& a, const ScoreRecord& b) -> std::string;
auto
Diff(const GeneralRecord& a, const GeneralRecord& b) -> std::string;

/** Turn a path from RageFileManager::ResolvePath into one the OS accepts
 * (strips the leading '/' of "/C:/..." on Windows; otherwise unchanged).
 * Every function in this namespace applies it to the paths it is given. */
auto
NativePath(const std::string& path) -> std::string;

/* Small filesystem helpers working on real paths (UTF-8). */
auto
FileExists(const std::string& path) -> bool;
auto
RemoveFile(const std::string& path) -> bool;
/** Atomic rename, replacing `to` if it exists. */
auto
RenameFile(const std::string& from, const std::string& to) -> bool;
/** Remove `path` together with its -journal / -wal / -shm companions. */
void
RemoveDatabaseFiles(const std::string& path);

} // namespace ProfileStore

#endif
