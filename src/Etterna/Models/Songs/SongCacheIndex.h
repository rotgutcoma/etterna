#ifndef SONG_CACHE_INDEX_H
#define SONG_CACHE_INDEX_H

#include "Etterna/FileTypes/IniFile.h"
#include "Etterna/Models/Songs/Song.h"
#include "arch/LoadingWindow/LoadingWindow.h"

#include <SQLiteCpp/SQLiteCpp.h>
#include <SQLiteCpp/VariadicBind.h>

#include <functional>
#include <mutex>

class SongDBCacheItem
{
};
class SongCacheIndex
{
	IniFile CacheIndex;
	static std::string MangleName(const std::string& Name);

	bool OpenDB();
	void ResetDB();
	void DeleteDB();
	void CreateDBTables() const;
	bool DBEmpty{ true };
	SQLite::Transaction* curTransaction{ nullptr };

	/* Songs are loaded from disk (and cached) on many threads at once, but
	 * they all share one connection. Caching a song is a sequence of
	 * statements whose later steps depend on the row ids produced by earlier
	 * ones (sqlite3_last_insert_rowid is per connection), so every write
	 * sequence must hold this lock for its whole duration. */
	mutable std::mutex writeMutex;

	// Callers must hold writeMutex.
	void DeleteSongsWhere(
	  const std::string& songCondition,
	  const std::function<void(SQLite::Statement&)>& bindCondition) const;
	int64_t InsertStepsTimingData(const TimingData& timing) const;
	void InsertSteps(Steps* pSteps, int64_t songID) const;

  public:
	SQLite::Database* db{ nullptr };
	SongCacheIndex();
	~SongCacheIndex();
	void LoadCache(
	  LoadingWindow* ld,
	  std::vector<std::pair<std::pair<std::string, unsigned int>, Song*>*>&
		cache);
	// Remove the cache entry for dir that was stored with the given dir hash.
	void DeleteSongFromDB(const std::string& dir, unsigned int dirHash) const;
	void DeleteSongFromDBByDir(const std::string& dir) const;
	static std::string GetCacheFilePath(const std::string& sGroup,
										const std::string& sPath);
	unsigned GetCacheHash(const std::string& path) const;
	bool delay_save_cache;

	bool CacheSong(Song& song) const;
	void StartTransaction();
	void FinishTransaction();
};

extern SongCacheIndex*
  SONGINDEX; // global and accessible from anywhere in our program

#endif
