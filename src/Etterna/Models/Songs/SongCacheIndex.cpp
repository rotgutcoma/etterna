#include "Etterna/Globals/global.h"
#include "RageUtil/File/RageFileManager.h"
#include "Core/Services/Locator.hpp"
#include "RageUtil/Utils/RageUtil.h"
#include "RageUtil/Misc/RageThreads.h"
#include "Etterna/Models/NoteData/NoteData.h"
#include "Etterna/Singletons/GameManager.h"
#include "Etterna/Models/Songs/Song.h"
#include "SongCacheIndex.h"
#include "arch/LoadingWindow/LoadingWindow.h"
#include "Etterna/Globals/SpecialFiles.h"
#include "Etterna/Models/Misc/CommonMetrics.h"
#include "Etterna/Models/StepsAndStyles/Steps.h"
#include "Etterna/Models/NoteLoaders/NotesLoaderSSC.h"
#include "Etterna/Models/NoteWriters/NotesWriterSSC.h"
#include <SQLiteCpp/SQLiteCpp.h>
#include <SQLiteCpp/Column.h>
#include "sqlite3.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <string_view>
#include <thread>

/*
 * A quick explanation of song cache hashes: Each song has two hashes; a hash of
 * the song path, and a hash of the song directory.  The former is
 * Song::GetCacheFilePath; it stays the same if the contents of the directory
 * change.  The latter is GetHashForDirectory(m_sSongDir), and changes on each
 * modification.
 *
 * The file hash is used as the cache filename.  We don't want to use the
 * directory hash: if we do that, then we'll write a new cache file every time
 * the song changes, and they'll accumulate or we'll have to be careful to
 * delete them.
 *
 * The directory hash is stored in here, indexed by the song path, and used to
 * determine if a song has changed.
 *
 * Another advantage of this system is that we can load songs from cache given
 * only their path; we don't have to actually look in the directory (to find out
 * the directory hash) in order to find the cache file.
 */
const std::string CACHE_DB = SpecialFiles::CACHE_DIR + "cache.db";
// 249: purge caches corrupted by the concurrent CacheSong row id race.
const unsigned int CACHE_DB_VERSION = 249;

SongCacheIndex* SONGINDEX; // global and accessible from anywhere in our program

std::string
SongCacheIndex::GetCacheFilePath(const std::string& sGroup,
								 const std::string& sPath)
{
	/* Don't use GetHashForFile, since we don't want to spend time
	 * checking the file size and date. */
	std::string s;

	if (sPath.size() > 2 && sPath[0] == '/' && sPath[sPath.size() - 1] == '/')
		s.assign(sPath, 1, sPath.size() - 2);
	else if (sPath.size() > 1 && sPath[0] == '/')
		s.assign(sPath, 1, sPath.size() - 1);
	else
		s = sPath;
	/* Change slashes and invalid utf-8 characters to _.
	 * http://en.wikipedia.org/wiki/UTF-8
	 * Mac OS X doesn't support precomposed unicode characters in files names
	 * and so we should probably replace them with combining diacritics.
	 * XXX How do we do this and is it even worth it? */
	const auto* invalid =
	  "/\xc0\xc1\xfe\xff\xf8\xf9\xfa\xfb\xfc\xfd\xf5\xf6\xf7";
	for (auto pos = s.find_first_of(invalid); pos != std::string::npos;
		 pos = s.find_first_of(invalid, pos))
		s[pos] = '_';
	// CACHE_DIR ends with a /.
	return ssprintf(
	  "%s%s/%s", SpecialFiles::CACHE_DIR.c_str(), sGroup.c_str(), s.c_str());
}

SongCacheIndex::SongCacheIndex()
{
	// Should prevent crashes when /Cache/ doesnt exist
	if (!FILEMAN->IsADirectory(SpecialFiles::CACHE_DIR))
		FILEMAN->CreateDir(SpecialFiles::CACHE_DIR);
	DBEmpty = !OpenDB();
	delay_save_cache = false;
}

int64_t
SongCacheIndex::InsertStepsTimingData(const TimingData& timing) const
{
	SQLite::Statement insertTimingData(*db,
									   "INSERT INTO timingdatas VALUES (NULL, "
									   "?, ?, ?, "
									   "?, ?, ?, ?, "
									   "?, ?, ?, ?, ?)");
	/*SQLite::Statement insertTimingData(*db, "INSERT INTO timingdatas VALUES
	   (NULL, " "OFFSET=?, BPMS=?, STOPS=?, " "DELAYS=?, WARPS=?,
	   TIMESIGNATURESEGMENT=?, TICKCOUNTS=?, " "COMBOS=?, SPEEDS=?, SCROLLS=?,
	   FAKES=?, LABELS=?)");*/
	int timingDataIndex = 1;
	insertTimingData.bind(timingDataIndex++, timing.m_fBeat0OffsetInSeconds);
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_BPM);
		std::string bpms;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const BPMSegment* segment = ToBPM(seg);
				bpms.append(ssprintf("%.6f=%.6f,",
									 NoteRowToBeat(segment->GetRow()),
									 segment->GetBPM()));
			}
			bpms = bpms.substr(0, bpms.size() - 1); // Remove trailing ','
		}
		insertTimingData.bind(timingDataIndex++, bpms);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_STOP);
		std::string stops;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const StopSegment* segment = ToStop(seg);
				stops.append(ssprintf("%.6f=%.6f,",
									  NoteRowToBeat(segment->GetRow()),
									  segment->GetPause()));
			}
			stops = stops.substr(0, stops.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, stops);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_DELAY);
		std::string delays;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const DelaySegment* segment = ToDelay(seg);
				delays.append(ssprintf("%.6f=%.6f,",
									   NoteRowToBeat(segment->GetRow()),
									   segment->GetPause()));
			}
			delays = delays.substr(0, delays.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, delays);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_WARP);
		std::string warps;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const WarpSegment* segment = ToWarp(seg);
				warps.append(ssprintf("%.6f=%.6f,",
									  NoteRowToBeat(segment->GetRow()),
									  segment->GetLength()));
			}
			warps = warps.substr(0, warps.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, warps);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_TIME_SIG);
		std::string timesigs;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const TimeSignatureSegment* segment = ToTimeSignature(seg);
				timesigs.append(ssprintf("%.6f=%d=%d,",
										 NoteRowToBeat(segment->GetRow()),
										 segment->GetNum(),
										 segment->GetDen()));
			}
			timesigs =
			  timesigs.substr(0, timesigs.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, timesigs);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_TICKCOUNT);
		std::string ticks;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const TickcountSegment* segment = ToTickcount(seg);
				ticks.append(ssprintf("%.6f=%d,",
									  NoteRowToBeat(segment->GetRow()),
									  segment->GetTicks()));
			}
			ticks = ticks.substr(0, ticks.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, ticks);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_COMBO);
		std::string combos;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const ComboSegment* segment = ToCombo(seg);
				if (segment->GetCombo() == segment->GetMissCombo()) {
					combos.append(ssprintf("%.6f=%d,",
										   NoteRowToBeat(segment->GetRow()),
										   segment->GetCombo()));
				} else {
					combos.append(ssprintf("%.6f=%d=%d,",
										   NoteRowToBeat(segment->GetRow()),
										   segment->GetCombo(),
										   segment->GetMissCombo()));
				}
			}
			combos = combos.substr(0, combos.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, combos);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_SPEED);
		std::string speeds;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const SpeedSegment* segment = ToSpeed(seg);
				speeds.append(ssprintf("%.6f=%.6f=%.6f=%hd,",
									   NoteRowToBeat(segment->GetRow()),
									   segment->GetRatio(),
									   segment->GetDelay(),
									   segment->GetUnit()));
			}
			speeds = speeds.substr(0, speeds.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, speeds);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_SCROLL);
		std::string scrolls;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const ScrollSegment* segment = ToScroll(seg);
				scrolls.append(ssprintf("%.6f=%.6f,",
										NoteRowToBeat(segment->GetRow()),
										segment->GetRatio()));
			}
			scrolls =
			  scrolls.substr(0, scrolls.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, scrolls);
	}
	{
		auto const& segs = timing.GetTimingSegments(SEGMENT_LABEL);
		std::string labels;
		if (!segs.empty()) {
			for (auto&& seg : segs) {
				const LabelSegment* segment = ToLabel(seg);
				if (!segment->GetLabel().empty()) {
					labels.append(ssprintf("%.6f=%s,",
										   NoteRowToBeat(segment->GetRow()),
										   segment->GetLabel().c_str()));
				}
			}
			labels = labels.substr(0, labels.size() - 1); // Remove trailing ','

		}
		insertTimingData.bind(timingDataIndex++, labels);
	}
	// Let failures propagate: returning last_insert_rowid after a failed
	// insert would hand back the id of some unrelated row.
	insertTimingData.exec();
	return db->getLastInsertRowid();
}

void
SongCacheIndex::InsertSteps(Steps* pSteps, int64_t songID) const
{
	SQLite::Statement insertSteps(*db,
								  "INSERT INTO steps VALUES (NULL, "
								  "?, ?, ?, ?, ?, "
								  "?, ?, ?, "
								  "?, ?, ?, "
								  "?, ?, ?, ?, ?, ?, ?, ?)");
	auto stepsIndex = 1;
	insertSteps.bind(stepsIndex++, pSteps->GetChartName());
	insertSteps.bind(stepsIndex++, pSteps->m_StepsTypeStr);
	insertSteps.bind(stepsIndex++, pSteps->GetDescription());
	insertSteps.bind(stepsIndex++, pSteps->GetChartStyle());
	insertSteps.bind(stepsIndex++, pSteps->GetDifficulty());
	insertSteps.bind(stepsIndex++, pSteps->GetMeter());

	const auto o = pSteps->GetAllMSD();
	insertSteps.bind(stepsIndex++, NotesWriterSSC::MSDToString(o));

	insertSteps.bind(stepsIndex++,
					 SmEscape(pSteps->GetChartKey()).c_str()); // chartkey

	insertSteps.bind(stepsIndex++, pSteps->GetMusicFile()); // musicfile

	std::vector<std::string> asRadarValues;
	const auto& rv = pSteps->GetRadarValues();
	FOREACH_ENUM(RadarCategory, rc)
	asRadarValues.emplace_back(ssprintf("%i", rv[rc]));
	insertSteps.bind(stepsIndex++, join(",", asRadarValues).c_str());

	insertSteps.bind(stepsIndex++, pSteps->GetCredit());

	// If the Steps TimingData is not empty, then they have their own
	// timing.  Write out the corresponding tags.
	if (pSteps->m_Timing.empty()) {
		insertSteps.bind(stepsIndex++);
	} else {
		const auto timingDataID = InsertStepsTimingData(pSteps->m_Timing);
		insertSteps.bind(stepsIndex++, timingDataID);
	}

	switch (pSteps->GetDisplayBPM()) {
		case DISPLAY_BPM_ACTUAL:
			insertSteps.bind(stepsIndex++);
			insertSteps.bind(stepsIndex++);
			break;
		case DISPLAY_BPM_SPECIFIED: {
			insertSteps.bind(stepsIndex++, pSteps->GetMinBPM());
			insertSteps.bind(stepsIndex++, pSteps->GetMaxBPM());
			break;
		}
		case DISPLAY_BPM_RANDOM:
			insertSteps.bind(stepsIndex++);
			insertSteps.bind(stepsIndex++, 0.0);
			break;
		default:
			insertSteps.bind(stepsIndex++);
			insertSteps.bind(stepsIndex++);
			break;
	}
	insertSteps.bind(stepsIndex++, pSteps->firstsecond);
	insertSteps.bind(stepsIndex++, pSteps->lastsecond);
	insertSteps.bind(stepsIndex++, pSteps->GetFilename().c_str());
	auto* td = pSteps->GetTimingData();
	NoteData nd;
	pSteps->GetNoteData(nd);
	auto serializednd = nd.SerializeNoteData2(td);
	insertSteps.bind(stepsIndex++,
					 serializednd.data(),
					 static_cast<int>(serializednd.size() * sizeof(NoteInfo)));
	insertSteps.bind(stepsIndex++, static_cast<int64_t>(songID));
	insertSteps.exec();
}
/*	Save a song to the cache db*/
bool
SongCacheIndex::CacheSong(Song& song) const
{
	// The row is keyed on this; deleting by anything else leaves duplicates.
	const auto& dir = song.GetSongDir();
	Locator::getLogger()->debug("Caching song {}", dir);
	// Hashing touches the filesystem; do it before taking the lock.
	const auto dirHash = GetHashForDirectory(dir);
	std::lock_guard<std::mutex> lock(writeMutex);
	try {
		DeleteSongsWhere("DIR=?", [&dir](SQLite::Statement& s) {
			s.bind(1, dir);
		});
		SQLite::Statement insertSong(*db,
									 "INSERT INTO songs VALUES (NULL, "
									 "?, ?, ?, ?, ?, "
									 "?, ?, ?, "
									 "?, ?, ?, ?, "
									 "?, ?, ?, ?, "
									 "?, ?, ?, ?, ?, "
									 "?, ?, ?, ?, "
									 "?, ?, ?, ?, ?, ?, "
									 "?, ?, ?, ?, "
									 "?, ?, ?, ?, "
									 "?, ?, ?, "
									 "?, ?, ?, "
									 "?, ?, ?, ?, ?, ?, "
									 "?, ?, ?, ?, "
									 "?, ?, ?, ?, "
									 "?, ?, ?)");
		int index = 1;
		insertSong.bind(index++, STEPFILE_VERSION_NUMBER);
		insertSong.bind(index++, song.m_sMainTitle);
		insertSong.bind(index++, song.m_sSubTitle);
		insertSong.bind(index++, song.m_sArtist);
		insertSong.bind(index++, song.m_sMainTitleTranslit);
		insertSong.bind(index++, song.m_sSubTitleTranslit);
		insertSong.bind(index++, song.m_sArtistTranslit);
		insertSong.bind(index++, song.m_sGenre);
		insertSong.bind(index++, song.m_sOrigin);
		insertSong.bind(index++, song.m_sCredit);
		insertSong.bind(index++, song.m_sBannerFile);
		insertSong.bind(index++, song.m_sBackgroundFile);
		insertSong.bind(index++, song.m_sPreviewVidFile);
		insertSong.bind(index++, song.m_sJacketFile);
		insertSong.bind(index++, song.m_sCDFile);
		insertSong.bind(index++, song.m_sDiscFile);
		insertSong.bind(index++, song.m_sLyricsFile);
		insertSong.bind(index++, song.m_sCDTitleFile);
		insertSong.bind(index++, song.m_sMusicFile);
		insertSong.bind(index++, song.m_PreviewFile);
		auto vs = song.GetInstrumentTracksToVectorString();
		if (!vs.empty()) {
			auto s = join(",", vs);
			insertSong.bind(index++, s);
		} else {
			insertSong.bind(index++);
		}
		insertSong.bind(index++, song.m_SongTiming.m_fBeat0OffsetInSeconds);
		insertSong.bind(index++, song.m_fMusicSampleStartSeconds);
		insertSong.bind(index++, song.m_fMusicSampleLengthSeconds);
		// Selectable should be stored as int
		switch (song.m_SelectionDisplay) {
			default:
				ASSERT_M(0,
						 "An invalid selectable value was found for this "
						 "song!"); // fall through
			case Song::SHOW_ALWAYS:
				insertSong.bind(index++, 0);
				break;
			case Song::SHOW_NEVER:
				insertSong.bind(index++, 1);
				break;
		}

		switch (song.m_DisplayBPMType) {
			case DISPLAY_BPM_ACTUAL:
				// write nothing(Both nulls)
				insertSong.bind(index++);
				insertSong.bind(index++);
				break;
			case DISPLAY_BPM_SPECIFIED:
				insertSong.bind(index++, song.m_fSpecifiedBPMMin);
				insertSong.bind(index++, song.m_fSpecifiedBPMMax);
				break;
			case DISPLAY_BPM_RANDOM:
				// Write only one as null
				insertSong.bind(index++);
				insertSong.bind(index++, 0.0);
				break;
			default:
				insertSong.bind(index++);
				insertSong.bind(index++);
				break;
		}
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_BPM, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_STOP, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_DELAY, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_WARP, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_TIME_SIG, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n",
			   song.m_SongTiming.ToVectorString(SEGMENT_TICKCOUNT, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_COMBO, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_SPEED, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_SCROLL, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_FAKE, 3)));
		insertSong.bind(
		  index++,
		  join(",\r\n", song.m_SongTiming.ToVectorString(SEGMENT_LABEL, 3)));
		if (song.GetSpecifiedLastSecond() > 0) {
			insertSong.bind(index++, song.GetSpecifiedLastSecond());
		} else {
			insertSong.bind(index++);
		}
		/* Theres only 2 background layers
		// @brief The different background layers available.
		enum BackgroundLayer
		{
			BACKGROUND_LAYER_1,
			BACKGROUND_LAYER_2,
			//BACKGROUND_LAYER_3, // StepCollection get
			NUM_BackgroundLayer,
			BACKGROUND_LAYER_Invalid
		}; */
		FOREACH_BackgroundLayer(b)
		{
			std::string bgchanges;
			if (song.GetBackgroundChanges(b).empty()) {
				insertSong.bind(index++);
				continue; // skip
			}
			for (auto& bgc : song.GetBackgroundChanges(b)) {
				bgchanges.append(bgc.ToString() + ",");
			}

			/* If there's an animation plan at all, add a dummy "-nosongbg-" tag
			 * to indicate that this file doesn't want a song BG entry added at
			 * the end. See SSCLoader::TidyUpData. This tag will be removed on
			 * load. Add it at a very high beat, so it won't cause problems if
			 * loaded in older versions. */
			if (b == 0 && !song.GetBackgroundChanges(b).empty()) {
				bgchanges.append("99999=-nosongbg-=1.000=0=0=0");
			}
			insertSong.bind(index++, bgchanges);
		}

		if (!song.GetForegroundChanges().empty()) {
			std::string fgchanges;
			for (auto const& bgc : song.GetForegroundChanges()) {
				fgchanges.append(bgc.ToString() + ",");
			}
			insertSong.bind(index++, fgchanges);
		} else {
			insertSong.bind(index++);
		}

		if (!song.m_vsKeysoundFile.empty()) {
			std::string keysounds;
			for (unsigned i = 0; i < song.m_vsKeysoundFile.size(); i++) {
				keysounds.append(song.m_vsKeysoundFile[i]);
				if (i != song.m_vsKeysoundFile.size() - 1) {
					keysounds.append(",");
				}
			}
			insertSong.bind(index++, keysounds);
		} else {
			insertSong.bind(index++);
		}
		insertSong.bind(index++, song.GetFirstSecond());
		insertSong.bind(index++, song.GetLastSecond());
		insertSong.bind(index++, song.m_sSongFileName.c_str());
		insertSong.bind(index++, static_cast<int>(song.m_bHasMusic));
		insertSong.bind(index++, static_cast<int>(song.m_bHasBanner));
		insertSong.bind(index++, song.m_fMusicLengthSeconds);
		insertSong.bind(index++, dirHash);
		insertSong.bind(index++, dir);

		insertSong.bind(index++, song.m_sMusicPath);
		insertSong.bind(index++, song.m_PreviewPath);
		insertSong.bind(index++, song.m_sBannerPath);
		insertSong.bind(index++, song.m_sJacketPath);
		insertSong.bind(index++, song.m_sCDPath);
		insertSong.bind(index++, song.m_sDiscPath);
		insertSong.bind(index++, song.m_sLyricsPath);
		insertSong.bind(index++, song.m_sBackgroundPath);
		insertSong.bind(index++, song.m_sCDTitlePath);
		insertSong.bind(index++, song.m_sPreviewVidPath);
		insertSong.bind(index++, song.GetDateAdded().GetString());

		insertSong.exec();
		const auto songID = db->getLastInsertRowid();
		auto vpStepsToSave = song.GetStepsToSave();
		for (auto* steps : vpStepsToSave) {
			if (steps->m_StepsType >= NUM_StepsType) {
				Locator::getLogger()->info("Not caching unrecognized stepstype in file {}",
						  dir.c_str());
				continue;
			}
			if (steps->GetChartKey().empty()) { // Avoid writing cache tags for
												// invalid chartkey files(empty
												// steps) -Mina
				Locator::getLogger()->info("Not caching empty difficulty in file {}",
						  dir.c_str());
				continue;
			}
			try {
				InsertSteps(steps, songID);
			} catch (std::exception& e) {
				Locator::getLogger()->warn(
				  "Failed to cache a chart of {}: {}", dir, e.what());
			}
		}
		return true;
	} catch (std::exception& e) {
		Locator::getLogger()->warn("Error saving song {} to cache db: {}", dir.c_str(), e.what());
		return false;
	}
}

/*	Reset the DB/
Must be open already	*/
void
SongCacheIndex::DeleteDB()
{
	// A transaction must not outlive the connection it belongs to.
	delete curTransaction;
	curTransaction = nullptr;
	delete db;
	db = nullptr;
	FILEMAN->Remove(CACHE_DB);
	try {
		db = new SQLite::Database(FILEMAN->ResolvePath(CACHE_DB),
								  SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE |
									SQLITE_OPEN_FULLMUTEX);
	} catch (std::exception& e) {
		Locator::getLogger()->warn("Error reading cache db: {}", e.what());
	}
}
void
SongCacheIndex::ResetDB()
{
	const auto inTransaction = curTransaction != nullptr;
	DeleteDB();
	CreateDBTables();
	if (inTransaction)
		StartTransaction();
}
void
SongCacheIndex::CreateDBTables() const
{
	if (db == nullptr)
		return;
	try {
		db->exec("CREATE TABLE IF NOT EXISTS dbinfo (ID INTEGER PRIMARY KEY, "
				 "VERSION INTEGER)");
		db->exec(
		  "CREATE TABLE IF NOT EXISTS timingdatas (ID INTEGER PRIMARY KEY, "
		  "OFFSET TEXT, BPMS TEXT, STOPS TEXT, "
		  "DELAYS TEXT, WARPS TEXT, TIMESIGNATURESEGMENT TEXT, TICKCOUNTS "
		  "TEXT, "
		  "COMBOS TEXT, SPEEDS TEXT, SCROLLS TEXT, FAKES TEXT, LABELS TEXT)");
		db->exec(
		  "CREATE TABLE IF NOT EXISTS songs (ID INTEGER PRIMARY KEY, "
		  "VERSION FLOAT, TITLE TEXT, SUBTITLE TEXT, ARTIST TEXT, "
		  "TITLETRANSLIT TEXT, "
		  "SUBTITLETRANSLIT TEXT, ARTISTTRANSLIT TEXT, GENRE TEXT, "
		  "ORIGIN TEXT, CREDIT TEXT, BANNER TEXT, BACKGROUND TEXT, "
		  "PREVIEWVID TEXT, JACKET TEXT, CDIMAGE TEXT, DISCIMAGE TEXT, "
		  "LYRICSFILE TEXT, CDTITLE TEXT, MUSIC TEXT, PREVIEW TEXT, "
		  "INSTRUMENTTRACK TEXT, "
		  "OFFSET FLOAT, SAMPLESTART FLOAT, SAMPLELENGTH FLOAT, SELECTABLE "
		  "INTEGER, "
		  "DISPLAYBPMMIN FLOAT, DISPLAYBPMMAX FLOAT, BPMS TEXT, STOPS TEXT, "
		  "DELAYS TEXT, WARPS TEXT, "
		  "TIMESIGNATURES TEXT, TICKCOUNTS TEXT, COMBOS TEXT, SPEEDS TEXT, "
		  "SCROLLS TEXT, FAKES TEXT, LABELS TEXT, LASTSECONDHINT FLOAT, "
		  "BGCHANGESLAYER1 TEXT, BGCHANGESLAYER2 TEXT, FGCHANGES TEXT, "
		  "KEYSOUNDS TEXT, FIRSTSECOND FLOAT, LASTSECOND FLOAT, "
		  "SONGFILENAME TEXT, HASMUSIC INTEGER, HASBANNER INTEGER, "
		  "MUSICLENGTH FLOAT, DIRHASH INTEGER, DIR TEXT, "
		  "MUSICPATH TEXT, PREVIEWPATH TEXT, BANNERPATH TEXT, JACKETPATH TEXT, "
		  "CDPATH TEXT, DISCPATH TEXT, LYRICSPATH TEXT, BACKGROUNDPATH TEXT, "
		  "CDTITLEPATH TEXT, PREVIEWVIDPATH TEXT, DATEADDED TEXT)");
		db->exec(
		  "CREATE TABLE IF NOT EXISTS steps (id INTEGER PRIMARY KEY, "
		  "CHARTNAME TEXT, STEPSTYPE TEXT, DESCRIPTION TEXT, CHARTSTYLE "
		  "TEXT, DIFFICULTY INTEGER, "
		  "METER INTEGER, MSD TEXT, CHARTKEY TEXT, "
		  "MUSIC TEXT, RADARVALUES TEXT, CREDIT TEXT, "
		  "TIMINGDATAID INTEGER, DISPLAYBPMMIN FLOAT, DISPLAYBPMMAX FLOAT, "
		  "FIRSTSECOND FLOAT, LASTSECOND FLOAT, "
		  "STEPFILENAME TEXT, SERIALIZEDNOTEDATA BLOB, SONGID INTEGER, "
		  "CONSTRAINT fk_songid FOREIGN KEY (SONGID) REFERENCES songs(ID), "
		  "CONSTRAINT fk_timingdataid FOREIGN KEY (TIMINGDATAID) REFERENCES "
		  "timingdatas(ID), "
		  "CONSTRAINT unique_diff UNIQUE(SONGID, DIFFICULTY, STEPSTYPE, "
		  "CHARTNAME))");
		db->exec("CREATE INDEX IF NOT EXISTS idx_dirs "
				 "ON songs(DIR, DIRHASH)");
		db->exec("CREATE INDEX IF NOT EXISTS idx_timingdatas "
				 "ON timingdatas(ID)");
		db->exec("CREATE INDEX IF NOT EXISTS idx_steps "
				 "ON steps(SONGID)");
		db->exec("INSERT INTO dbinfo VALUES (NULL, " +
				 std::to_string(CACHE_DB_VERSION) + ")");
	} catch (SQLite::Exception& e) {
		Locator::getLogger()->warn("Failed to create Cache DB Tables: {}", e.what());
	}
}
/*	Returns weather or not the db had valid data*/
bool
SongCacheIndex::OpenDB()
{
	const auto ret = FILEMAN->IsAFile("/" + CACHE_DB);
	if (!ret) {
		ResetDB();
		return false;
	}
	// Try to open ane existing db
	try {
		db = new SQLite::Database(FILEMAN->ResolvePath(CACHE_DB),
								  SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE |
									SQLITE_OPEN_FULLMUTEX);
		StartTransaction();
		SQLite::Statement qDBInfo(*db, "SELECT * FROM dbinfo");

		// Should only have one row so no executeStep loop
		if (!qDBInfo.executeStep()) {
			if (curTransaction != nullptr) {
				delete curTransaction;
				curTransaction = nullptr;
			}
			ResetDB();
			return false;
		}
		const unsigned int cacheVersion = qDBInfo.getColumn(1);
		if (cacheVersion == CACHE_DB_VERSION) {
			FinishTransaction();
			return true;
		}
	} catch (std::exception& e) {
		Locator::getLogger()->warn("Error reading cache db: {}", e.what());
		if (curTransaction != nullptr) {
			delete curTransaction;
			curTransaction = nullptr;
		}
	}
	FinishTransaction();
	ResetDB();
	return false;
}

SongCacheIndex::~SongCacheIndex()
{
	// The transaction refers to db, so it has to go first.
	if (curTransaction != nullptr) {
		try {
			curTransaction->commit();
		} catch (...) {
			// DB transaction commit failed, we're destructing so we dont care.
			// There really shouldnt be a transaction left anyways
		}
		delete curTransaction;
		curTransaction = nullptr;
	}
	delete db;
	db = nullptr;
}

namespace {
/* Each loader thread gets a private read-only connection. Sharing the main
 * connection (opened with SQLITE_OPEN_FULLMUTEX) serializes every sqlite call,
 * which made the "parallel" load effectively single threaded. The statements
 * are prepared once per thread rather than once per song/chart. */
struct CacheReader
{
	SQLite::Database db;
	SQLite::Statement songs;
	SQLite::Statement steps;
	SQLite::Statement timing;

	explicit CacheReader(const std::string& path)
	  : db(path, SQLite::OPEN_READONLY | SQLite::OPEN_NOMUTEX)
	  , songs(db, "SELECT * FROM songs WHERE ID >= ? AND ID <= ? ORDER BY ID")
	  , steps(db, "SELECT * FROM steps WHERE SONGID=?")
	  , timing(db, "SELECT * FROM timingdatas WHERE ID=?")
	{
	}
};

std::pair<std::string, unsigned int>
SongFromStatement(Song* song, SQLite::Statement& query, CacheReader& reader);
} // namespace

void
SongCacheIndex::LoadCache(
  LoadingWindow* ld,
  std::vector<std::pair<std::pair<std::string, unsigned int>, Song*>*>& cache)
{
	using CacheEntry = std::pair<std::pair<std::string, unsigned int>, Song*>;
	Locator::getLogger()->info("Beginning LoadCache");

	std::vector<int64_t> ids;
	try {
		SQLite::Statement query(*db, "SELECT ID FROM songs ORDER BY ID");
		while (query.executeStep())
			ids.push_back(query.getColumn(0).getInt64());
	} catch (std::exception& e) {
		Locator::getLogger()->warn("Failed to list songs in Cache DB: {}",
								   e.what());
		return;
	}
	if (ids.empty()) {
		Locator::getLogger()->info("Finished LoadCache: cache is empty");
		return;
	}
	if (ld != nullptr) {
		ld->SetProgress(0);
		ld->SetIndeterminate(false);
		ld->SetText("Loading Cache\n");
		ld->SetTotalWork(static_cast<int>(ids.size()));
	}

	const auto threads = std::min<size_t>(
	  std::max(1U, std::thread::hardware_concurrency()), ids.size());
	const auto progressStep =
	  std::max(static_cast<int>(ids.size() / 100), 1);
	const auto path = FILEMAN->ResolvePath(CACHE_DB);

	ThreadData data;
	std::atomic<bool> failed(false);
	std::vector<std::vector<CacheEntry*>> parts(threads);
	auto load = [&](size_t index, int64_t firstId, int64_t lastId) {
		auto& part = parts[index];
		auto sinceUpdate = 0;
		try {
			CacheReader reader(path);
			reader.songs.bind(1, firstId);
			reader.songs.bind(2, lastId);
			while (!failed && reader.songs.executeStep()) {
				auto* song = new Song;
				auto key = SongFromStatement(song, reader.songs, reader);
				part.push_back(new CacheEntry(std::move(key), song));
				if (++sinceUpdate == progressStep) {
					data._progress += sinceUpdate;
					sinceUpdate = 0;
					data.setUpdated(true);
				}
			}
		} catch (std::exception& e) {
			Locator::getLogger()->warn("Error reading cache: {}", e.what());
			failed = true;
		}
		data._threadsFinished++;
		data.setUpdated(true);
	};

	// Split the song ids into contiguous, equally sized ranges.
	std::vector<std::thread> threadpool;
	threadpool.reserve(threads);
	for (size_t i = 0; i < threads; i++) {
		const auto begin = ids.size() * i / threads;
		const auto end = ids.size() * (i + 1) / threads;
		threadpool.emplace_back(load, i, ids[begin], ids[end - 1]);
	}
	Locator::getLogger()->info("LoadCache Started {} Threads", threads);
	// Clear the flag before the completion check so the last worker's
	// notification can't be lost (see parallelExecution).
	for (;;) {
		data.setUpdated(false);
		if (data._threadsFinished >= static_cast<int>(threads))
			break;
		if (ld != nullptr)
			ld->SetProgress(data._progress);
		data.waitForUpdate();
	}
	for (auto& thread : threadpool)
		thread.join();

	if (failed) {
		for (auto& part : parts) {
			for (auto* entry : part) {
				delete entry->second;
				delete entry;
			}
		}
		Locator::getLogger()->warn(
		  "Cache DB could not be read and will be rebuilt");
		ResetDB();
		return;
	}

	cache.reserve(cache.size() + ids.size());
	for (auto& part : parts)
		cache.insert(cache.end(), part.begin(), part.end());
	Locator::getLogger()->info("Finished LoadCache");
}

void
SongCacheIndex::DeleteSongsWhere(
  const std::string& songCondition,
  const std::function<void(SQLite::Statement&)>& bindCondition) const
{
	const auto songIDs = "SELECT ID FROM songs WHERE " + songCondition;
	SQLite::Statement timings(*db,
							  "DELETE FROM timingdatas WHERE ID IN (SELECT "
							  "TIMINGDATAID FROM steps WHERE SONGID IN (" +
								songIDs + "))");
	SQLite::Statement steps(*db,
							"DELETE FROM steps WHERE SONGID IN (" + songIDs +
							  ")");
	SQLite::Statement songs(*db, "DELETE FROM songs WHERE " + songCondition);
	for (auto* statement : { &timings, &steps, &songs }) {
		bindCondition(*statement);
		statement->exec();
	}
}
void
SongCacheIndex::DeleteSongFromDB(const std::string& dir,
								 unsigned int dirHash) const
{
	std::lock_guard<std::mutex> lock(writeMutex);
	try {
		DeleteSongsWhere("DIR=? AND DIRHASH=?",
						 [&dir, dirHash](SQLite::Statement& s) {
							 s.bind(1, dir);
							 s.bind(2, dirHash);
						 });
	} catch (std::exception& e) {
		Locator::getLogger()->warn(
		  "Failed to delete {} from cache db: {}", dir, e.what());
	}
}
void
SongCacheIndex::DeleteSongFromDBByDir(const std::string& dir) const
{
	std::lock_guard<std::mutex> lock(writeMutex);
	try {
		DeleteSongsWhere("DIR=?",
						 [&dir](SQLite::Statement& s) { s.bind(1, dir); });
	} catch (std::exception& e) {
		Locator::getLogger()->warn(
		  "Failed to delete {} from cache db: {}", dir, e.what());
	}
}

unsigned
SongCacheIndex::GetCacheHash(const std::string& path) const
{
	unsigned iDirHash = 0;
	if (!CacheIndex.GetValue("Cache", MangleName(path), iDirHash))
		return 0;
	if (iDirHash == 0)
		++iDirHash; /* no 0 hash values */
	return iDirHash;
}

std::string
SongCacheIndex::MangleName(const std::string& Name)
{
	/* We store paths in an INI.  We can't store '='. */
	auto ret = Name;
	s_replace(ret, "=", "");
	return ret;
}

void
SongCacheIndex::StartTransaction()
{
	if (db == nullptr)
		return;
	if (curTransaction != nullptr)
		return;
	try {
		curTransaction = new SQLite::Transaction(*db);
	} catch (SQLite::Exception& e) {
		if (e.getErrorCode() == SQLITE_CORRUPT) {
			Locator::getLogger()->warn(
			  "Failed to start transaction because DB was malformed. Resetting "
			  "and trying again...");
			ResetDB();
			try {
				curTransaction = new SQLite::Transaction(*db);
			} catch (std::exception& ee) {
				Locator::getLogger()->error(
				  "Failed to start transaction after trying a second time: {}",
				  ee.what());
			}
		} else {
			Locator::getLogger()->warn(
			  "Failed to start transaction due to SQLite Exception {}: {}",
			  e.getErrorCode(),
			  e.what());
		}
	} catch (std::exception& e) {
		Locator::getLogger()->warn("Failed to start transaction due to exception: {}", e.what());
	}
}
void
SongCacheIndex::FinishTransaction()
{
	if (curTransaction == nullptr)
		return;
	try {
		curTransaction->commit();
	} catch (std::exception& e) {
		// DB transaction commit failed, we're destructing so we dont care.
		// There really shouldnt be a transaction left anyways
		Locator::getLogger()->warn(
		  "Failed to commit transaction due to exception: {}", e.what());
	}
	delete curTransaction;
	curTransaction = nullptr;
}

namespace {
/* The parsers below run for every chart on every startup, on many threads at
 * once. They avoid std::stringstream and strto*, which take locale locks that
 * make the loader threads contend with each other. */

float
ParseCachedFloat(std::string_view s)
{
	while (!s.empty() && s.front() == ' ')
		s.remove_prefix(1);
	auto value = 0.F;
	const auto [end, ec] =
	  std::from_chars(s.data(), s.data() + s.size(), value);
	if (ec != std::errc() || !std::isfinite(value))
		return 0.F;
	return value;
}

// Inverse of NotesWriterSSC::MSDToString: one group per rate separated by ':',
// each holding NUM_Skillset fixed width (5 character) values separated by ','.
std::vector<std::vector<float>>
ParseMSD(std::string_view s)
{
	std::vector<std::vector<float>> msd;
	size_t pos = 0;
	while (pos < s.size()) {
		auto end = s.find(':', pos);
		if (end == std::string_view::npos)
			end = s.size();
		const auto rate = s.substr(pos, end - pos);
		std::vector<float> values;
		values.reserve(NUM_Skillset);
		for (size_t i = 0; i < rate.size(); i += 6)
			values.push_back(ParseCachedFloat(rate.substr(i, 5)));
		values.resize(NUM_Skillset);
		msd.push_back(std::move(values));
		pos = end + 1;
	}
	return msd;
}

// Comma separated integers, one per RadarCategory.
RadarValues
ParseRadarValues(std::string_view s)
{
	RadarValues rv;
	rv.Zero();
	auto* p = s.data();
	const auto* end = s.data() + s.size();
	for (auto i = 0; i < NUM_RadarCategory && p < end; ++i) {
		auto value = 0;
		const auto [next, ec] = std::from_chars(p, end, value);
		rv[i] = ec == std::errc() ? value : 0;
		p = std::find(next, end, ',');
		if (p != end)
			++p;
	}
	return rv;
}

std::pair<std::string, unsigned int>
SongFromStatement(Song* song, SQLite::Statement& query, CacheReader& reader)
{
	SSCLoader loader;
	std::string dir;
	unsigned int dirhash = 0;

	try {
		const int64_t songid = query.getColumn(0);
		auto index = 1;
		song->m_fVersion =
		  static_cast<float>(static_cast<double>(query.getColumn(index++)));
		song->m_sMainTitle = static_cast<const char*>(query.getColumn(index++));
		song->m_sSubTitle = static_cast<const char*>(query.getColumn(index++));
		song->m_sArtist = static_cast<const char*>(query.getColumn(index++));
		song->m_sMainTitleTranslit =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sSubTitleTranslit =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sArtistTranslit =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sGenre = static_cast<const char*>(query.getColumn(index++));
		song->m_sOrigin = static_cast<const char*>(query.getColumn(index++));
		song->m_sCredit = static_cast<const char*>(query.getColumn(index++));
		Trim(song->m_sCredit);
		song->m_sBannerFile =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sBackgroundFile =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sPreviewVidFile =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sJacketFile =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sCDFile = static_cast<const char*>(query.getColumn(index++));
		song->m_sDiscFile = static_cast<const char*>(query.getColumn(index++));
		song->m_sLyricsFile =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sCDTitleFile =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sMusicFile = static_cast<const char*>(query.getColumn(index++));
		song->m_PreviewFile =
		  static_cast<const char*>(query.getColumn(index++));
		loader.ProcessInstrumentTracks(
		  *song, static_cast<const char*>(query.getColumn(index++)));
		song->m_SongTiming.m_fBeat0OffsetInSeconds =
		  static_cast<float>(static_cast<double>(query.getColumn(index++)));
		song->m_fMusicSampleStartSeconds =
		  static_cast<float>(static_cast<double>(query.getColumn(index++)));
		song->m_fMusicSampleLengthSeconds =
		  static_cast<float>(static_cast<double>(query.getColumn(index++)));

		auto selection = static_cast<int>(query.getColumn(index++));
		if (selection == 0)
			song->m_SelectionDisplay = song->SHOW_ALWAYS;
		else
			song->m_SelectionDisplay = song->SHOW_NEVER;

		auto bpmminIndex = index++;
		auto bpmmaxIndex = index++;
		auto BPMmin =
		  static_cast<float>(static_cast<double>(query.getColumn(bpmminIndex)));
		auto BPMmax =
		  static_cast<float>(static_cast<double>(query.getColumn(bpmmaxIndex)));
		if (query.isColumnNull(bpmminIndex) ||
			query.isColumnNull(bpmmaxIndex)) {
			if (query.isColumnNull(bpmminIndex) &&
				query.isColumnNull(bpmmaxIndex))
				song->m_DisplayBPMType = DISPLAY_BPM_ACTUAL;
			else
				song->m_DisplayBPMType = DISPLAY_BPM_RANDOM;
		} else {
			song->m_DisplayBPMType = DISPLAY_BPM_SPECIFIED;
			song->m_fSpecifiedBPMMin = BPMmin;
			song->m_fSpecifiedBPMMax = BPMmax;
		}

		auto title = song->GetMainTitle();
		SSCLoader::ProcessBPMs(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)),
		  title);
		SSCLoader::ProcessStops(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)),
		  title);
		loader.ProcessDelays(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)));
		SSCLoader::ProcessWarps(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)),
		  song->m_fVersion,
		  title);
		loader.ProcessTimeSignatures(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)));
		loader.ProcessTickcounts(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)));
		loader.ProcessCombos(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)));
		loader.ProcessSpeeds(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)));
		SSCLoader::ProcessScrolls(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)),
		  title);
		loader.ProcessFakes(song->m_SongTiming,
							static_cast<const char*>(query.getColumn(index++)));
		SSCLoader::ProcessLabels(
		  song->m_SongTiming,
		  static_cast<const char*>(query.getColumn(index++)),
		  title);

		song->SetSpecifiedLastSecond(
		  static_cast<float>(static_cast<double>(query.getColumn(index++))));

		std::string animations =
		  static_cast<const char*>(query.getColumn(index++));
		std::string animationstwo =
		  static_cast<const char*>(query.getColumn(index++));

		std::vector<std::string> aFGChangeExpressions;
		split(static_cast<const char*>(query.getColumn(index++)),
			  ",",
			  aFGChangeExpressions);

		for (size_t b = 0; b < aFGChangeExpressions.size(); ++b) {
			BackgroundChange change;
			if (loader.LoadFromBGChangesString(change,
											   aFGChangeExpressions[b])) {
				song->AddForegroundChange(change);
			}
		}
		std::string keysounds =
		  static_cast<const char*>(query.getColumn(index++));
		if (keysounds.length() >= 2 && keysounds.substr(0, 2) == "\\#") {
			keysounds = keysounds.substr(1);
		}
		split(keysounds, ",", song->m_vsKeysoundFile);
		song->SetFirstSecond(
		  static_cast<float>(static_cast<double>(query.getColumn(index++))));
		song->SetLastSecond(
		  static_cast<float>(static_cast<double>(query.getColumn(index++))));
		song->m_sSongFileName =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_bHasMusic = static_cast<int>(query.getColumn(index++)) != 0;
		song->m_bHasBanner = static_cast<int>(query.getColumn(index++)) != 0;
		song->m_fMusicLengthSeconds =
		  static_cast<float>(static_cast<double>(query.getColumn(index++)));
		dirhash = query.getColumn(index++);
		std::string dirt = query.getColumn(index++);
		dir = dirt;

		song->SetSongDir(dir);

		loader.ProcessBGChanges(*song, "BGCHANGES1", dir, animations);
		loader.ProcessBGChanges(*song, "BGCHANGES2", dir, animationstwo);

		Steps* pNewNotes = nullptr;

		auto& qSteps = reader.steps;
		qSteps.reset();
		qSteps.bind(1, songid);

		while (qSteps.executeStep()) {
			auto stepsIndex = 0;

			pNewNotes = song->CreateSteps();
			qSteps.getColumn(stepsIndex++);// stepsID
			std::string chartName =
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++));
			pNewNotes->SetChartName(chartName);
			std::string stepsType =
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++));
			pNewNotes->m_StepsType = GAMEMAN->StringToStepsType(stepsType);
			pNewNotes->m_StepsTypeStr = stepsType;
			std::string description =
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++));
			pNewNotes->SetDescription(description);
			pNewNotes->SetChartStyle(
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++)));
			pNewNotes->SetDifficulty(static_cast<Difficulty>(
			  static_cast<int>(qSteps.getColumn(stepsIndex++))));
			pNewNotes->SetMeter(qSteps.getColumn(stepsIndex++));

			pNewNotes->SetAllMSD(ParseMSD(static_cast<const char*>(
			  qSteps.getColumn(stepsIndex++))));

			pNewNotes->SetChartKey(
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++)));
			pNewNotes->SetMusicFile(
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++)));
			pNewNotes->SetCachedRadarValues(ParseRadarValues(
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++))));
			pNewNotes->SetCredit(
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++)));

			/* If this is called, the chart does not use the same attacks
			 * as the Song's timing. No other changes are required. */
			if (!qSteps.isColumnNull(stepsIndex)) {
				const int64_t timingID = qSteps.getColumn(stepsIndex++);
				auto timingIndex = 1; // Skip the first value, the id
				auto& qTiming = reader.timing;
				qTiming.reset();
				qTiming.bind(1, timingID);
				if (qTiming.executeStep()) {
					auto stepsTiming =
					  TimingData(song->m_SongTiming.m_fBeat0OffsetInSeconds);
					// Load timing data
					stepsTiming.m_fBeat0OffsetInSeconds = static_cast<float>(
					  static_cast<double>(qTiming.getColumn(timingIndex++)));
					SSCLoader::ProcessBPMs(stepsTiming,
										   static_cast<const char*>(
											 qTiming.getColumn(timingIndex++)),
										   dir);
					// steps_tag_handlers["BPMS"] = &SetStepsBPMs;
					SSCLoader::ProcessStops(stepsTiming,
											static_cast<const char*>(
											  qTiming.getColumn(timingIndex++)),
											dir);
					// steps_tag_handlers["STOPS"] = &SetStepsStops;
					SSCLoader::ProcessDelays(
					  stepsTiming,
					  static_cast<const char*>(
						qTiming.getColumn(timingIndex++)),
					  dir);
					// steps_tag_handlers["DELAYS"] = &SetStepsDelays;
					SSCLoader::ProcessWarps(stepsTiming,
											static_cast<const char*>(
											  qTiming.getColumn(timingIndex++)),
											song->m_fVersion,
											dir);
					// steps_tag_handlers["WARPS"] = &SetStepsWarps;
					SSCLoader::ProcessTimeSignatures(
					  stepsTiming,
					  static_cast<const char*>(
						qTiming.getColumn(timingIndex++)),
					  dir);
					// steps_tag_handlers["TIMESIGNATURES"] =
					// &SetStepsTimeSignatures;
					SSCLoader::ProcessTickcounts(
					  stepsTiming,
					  static_cast<const char*>(
						qTiming.getColumn(timingIndex++)),
					  dir);
					// steps_tag_handlers["TICKCOUNTS"] = &SetStepsTickCounts;
					SSCLoader::ProcessCombos(
					  stepsTiming,
					  static_cast<const char*>(
						qTiming.getColumn(timingIndex++)),
					  dir);
					// steps_tag_handlers["COMBOS"] = &SetStepsCombos;
					SSCLoader::ProcessSpeeds(
					  stepsTiming,
					  static_cast<const char*>(
						qTiming.getColumn(timingIndex++)),
					  dir);
					// steps_tag_handlers["SPEEDS"] = &SetStepsSpeeds;
					SSCLoader::ProcessScrolls(
					  stepsTiming,
					  static_cast<const char*>(
						qTiming.getColumn(timingIndex++)),
					  dir);
					// steps_tag_handlers["SCROLLS"] = &SetStepsScrolls;
					SSCLoader::ProcessFakes(stepsTiming,
											static_cast<const char*>(
											  qTiming.getColumn(timingIndex++)),
											dir);
					// steps_tag_handlers["FAKES"] = &SetStepsFakes;
					SSCLoader::ProcessLabels(
					  stepsTiming,
					  static_cast<const char*>(
						qTiming.getColumn(timingIndex++)),
					  dir);
					pNewNotes->m_Timing = stepsTiming;
				}
			} else
				qSteps.getColumn(stepsIndex++);

			auto bpmminIndex = stepsIndex++;
			auto bpmmaxIndex = stepsIndex++;
			auto BPMmin = static_cast<float>(
			  static_cast<double>(qSteps.getColumn(bpmminIndex)));
			auto BPMmax = static_cast<float>(
			  static_cast<double>(qSteps.getColumn(bpmmaxIndex)));
			if (qSteps.isColumnNull(bpmminIndex) ||
				qSteps.isColumnNull(bpmmaxIndex)) {
				if (qSteps.isColumnNull(bpmminIndex) &&
					qSteps.isColumnNull(bpmmaxIndex))
					pNewNotes->SetDisplayBPM(DISPLAY_BPM_ACTUAL);
				else
					pNewNotes->SetDisplayBPM(DISPLAY_BPM_RANDOM);
			} else {
				pNewNotes->SetDisplayBPM(DISPLAY_BPM_SPECIFIED);
				pNewNotes->SetMinBPM(BPMmin);
				pNewNotes->SetMaxBPM(BPMmax);
			}
			pNewNotes->SetFirstSecond(
			  static_cast<float>(qSteps.getColumn(stepsIndex++).getDouble()));
			pNewNotes->SetLastSecond(
			  static_cast<float>(qSteps.getColumn(stepsIndex++).getDouble()));
			// pNewNotes->SetSMNoteData("");
			pNewNotes->TidyUpData();
			pNewNotes->SetFilename(
			  static_cast<const char*>(qSteps.getColumn(stepsIndex++)));
			auto serialized_notedata_blob = qSteps.getColumn(stepsIndex++);
			const auto* serialized_notedata_data =
			  static_cast<const NoteInfo*>(serialized_notedata_blob.getBlob());
			auto serialized_notedata_size =
			  serialized_notedata_blob.getBytes() / sizeof(NoteInfo);
			// sqlite gives us null when the length is 0
			if (serialized_notedata_data != nullptr)
				pNewNotes->serializenotedatacache.assign(
				  serialized_notedata_data,
				  static_cast<const NoteInfo*>(serialized_notedata_data +
											   serialized_notedata_size));
			song->AddSteps(pNewNotes);
		}

		song->m_SongTiming.m_sFile =
		  dir; // songs still have their fallback timing.
		song->m_fVersion = STEPFILE_VERSION_NUMBER;

		song->m_sMusicPath = static_cast<const char*>(query.getColumn(index++));
		song->m_PreviewPath =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sBannerPath =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sJacketPath =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sCDPath = static_cast<const char*>(query.getColumn(index++));
		song->m_sDiscPath = static_cast<const char*>(query.getColumn(index++));
		song->m_sLyricsPath =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sBackgroundPath =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sCDTitlePath =
		  static_cast<const char*>(query.getColumn(index++));
		song->m_sPreviewVidPath =
		  static_cast<const char*>(query.getColumn(index++));

		// DateTime::FromString returns false if it fails, the default is Today
		DateTime d = DateTime();
		auto success = d.FromString(query.getColumn(index++));
		if (success)
			song->dateAdded = d;

	} catch (std::exception& e) {
		Locator::getLogger()->warn("Exception occurred while loading file from cache: {}", e.what());
	}

	SMLoader::TidyUpData(*song, true);

	if (song->m_sMainTitle.empty() ||
		(song->m_sMusicFile.empty() && song->m_vsKeysoundFile.empty())) {
		/*Locator::getLogger()->warn("Main title or music file for '{}' came up blank, forced to "
				  "fall back on TidyUpData to fix title and paths.  Do not use "
				  "# or ; in a song title.", dir.c_str());*/
		// Tell TidyUpData that it's not loaded from the cache because it needs
		// to hit the song folder to find the files that weren't found. -Kyz
		song->TidyUpData(false, false);
	}
	return { dir, dirhash };
}
} // namespace
