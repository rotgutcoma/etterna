#ifndef Profile_DB
#define Profile_DB

#include "GameConstantsAndTypes.h"

#include <string>
#include <vector>

class Profile;
struct HighScore;
namespace ProfileStore {
struct Snapshot;
struct GeneralRecord;
} // namespace ProfileStore

/**
 * @brief Loads and saves a profile using a SQLite database (Etterna.db).
 *
 * This replaces Etterna.xml as the storage for a profile's general data,
 * scores, favorites, goals and playlists. The actual file format lives in
 * ProfileStore; this class converts between the game objects and the plain
 * records ProfileStore works with, and implements the policies that keep the
 * user's data safe:
 *
 *  - Migration: a profile that only has Etterna.xml is loaded from the XML
 *    as before, written to a temporary database, read back and verified
 *    (against the in-memory profile, against the XML serializer, and against
 *    the keys present in the Etterna.xml file itself) and only then renamed
 *    to Etterna.db. Etterna.xml is never modified or deleted. If anything
 *    fails, the profile keeps using Etterna.xml exactly as before.
 *  - Backups: the first time a profile database is loaded each session, a
 *    verified copy is rotated into Etterna.db.bak1..3.
 *  - Corruption: a database that fails validation is renamed (never deleted)
 *    to Etterna.db.corrupt-<time>, and the newest valid backup is restored.
 *  - Unreadable or newer-version databases are never written to: saving is
 *    blocked for the session instead.
 *  - A save that would remove scores from the database first keeps a copy
 *    of the database as it was.
 */
class DBProfile
{
  public:
	enum class State
	{
		/** Normal operation: load/save Etterna.db. */
		Database,
		/** Migration failed: keep saving Etterna.xml like before. */
		XmlFallback,
		/** The profile data could not be read safely. Never write anything
		 * for this profile during this session. */
		Blocked,
	};

	static const std::string DB_FILENAME;

	/** Real filesystem path of the database for a profile directory
	 * (a virtual path like "/Save/LocalProfiles/00000000/"). */
	static auto DatabasePath(const std::string& profileDir) -> std::string;
	static auto DatabaseExists(const std::string& profileDir) -> bool;

	void Reset();
	[[nodiscard]] auto GetState() const -> State { return m_state; }
	[[nodiscard]] auto GetStateReason() const -> const std::string&
	{
		return m_reason;
	}
	void Block(const std::string& reason) const;

	/** Whether the profile may be written to `dir` right now. Also refuses
	 * (and blocks saving for the session) if an Etterna.db exists there that
	 * this session neither loaded nor created, so a profile that failed to
	 * be recognized can never be saved over the real data. Call before
	 * writing anything for the profile. */
	auto CanSave(const std::string& dir) const -> bool;

	/** Load the profile database into `profile` (and SCOREMAN).
	 * Returns Success, or FailedTampered. On failure, ShouldTryXml() says
	 * whether falling back to Etterna.xml is safe and sensible. */
	auto LoadFromDir(const std::string& dir, Profile* profile)
	  -> ProfileLoadResult;
	[[nodiscard]] auto ShouldTryXml() const -> bool { return m_tryXml; }

	/** Convert the profile that was just loaded from Etterna.xml into
	 * Etterna.db. Returns false (and switches to XmlFallback) if the
	 * conversion could not be verified. */
	auto MigrateFromXml(const std::string& dir, Profile* profile) -> bool;

	/** Write the profile to Etterna.db. */
	auto SaveToDir(const std::string& dir, const Profile* profile) const
	  -> bool;

	/** Build the records for everything that gets persisted. If `order` is
	 * given, it receives the HighScore each score record came from. */
	static void BuildSnapshot(const Profile* profile,
							  ProfileStore::Snapshot& out,
							  std::vector<const HighScore*>* order);
	/** Load records into a freshly initialized profile (and SCOREMAN). */
	static void ApplySnapshot(const ProfileStore::Snapshot& snap,
							  Profile* profile);

	static void BuildGeneral(const Profile* profile,
							 ProfileStore::GeneralRecord& g);
	static void ApplyGeneral(const ProfileStore::GeneralRecord& g,
							 Profile* profile);

  private:
	auto RecoverFromCorruption(const std::string& dir,
							   Profile* profile,
							   const std::string& why) -> ProfileLoadResult;
	static void MakeSessionBackup(const std::string& dbPath);
	static auto VerifyMigration(const std::string& dir,
								const Profile* profile,
								const ProfileStore::Snapshot& written,
								const ProfileStore::Snapshot& readBack,
								const std::vector<const HighScore*>& order)
	  -> std::string;

	// mutable: saving is const throughout the profile code, but a refused
	// save must still be able to block further saves
	mutable State m_state{ State::Database };
	mutable std::string m_reason;
	bool m_tryXml{ false };
	/** The database on disk is the one this session loaded or wrote. */
	mutable bool m_owned{ false };
};

#endif
