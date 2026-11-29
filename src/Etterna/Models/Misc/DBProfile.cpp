#include "Etterna/Globals/global.h"
#include "DBProfile.h"
#include "Profile.h"
#include "ProfileStore.h"
#include "Core/Services/Locator.hpp"
#include "Etterna/FileTypes/XmlFile.h"
#include "Etterna/FileTypes/XmlFileUtil.h"
#include "Etterna/Models/HighScore/HighScore.h"
#include "Etterna/Models/StepsAndStyles/Steps.h"
#include "Etterna/Singletons/GameManager.h"
#include "Etterna/Singletons/GameState.h"
#include "Etterna/Singletons/LuaManager.h"
#include "Etterna/Singletons/ProfileManager.h"
#include "Etterna/Singletons/ScoreManager.h"
#include "Etterna/Singletons/SongManager.h"
#include "RageUtil/File/RageFileManager.h"
#include "RageUtil/Utils/RageUtil.h"

#include <ghc/filesystem.hpp>

#include <chrono>
#include <memory>
#include <set>
#include <tuple>

using ProfileStore::Snapshot;

const std::string DBProfile::DB_FILENAME = "Etterna.db";

static const int NUM_ROTATING_BACKUPS = 3;

namespace {

auto
Log() -> decltype(Locator::getLogger())
{
	return Locator::getLogger();
}

auto
NowStamp() -> std::string
{
	auto s = DateTime::GetNowDateTime().GetString();
	for (auto& c : s) {
		if (c == ' ')
			c = '_';
		else if (c == ':')
			c = '-';
	}
	return s;
}

auto
BackupPath(const std::string& dbPath, int i) -> std::string
{
	return dbPath + ".bak" + std::to_string(i);
}

auto
XmlVirtualPath(const std::string& dir) -> std::string
{
	return dir + PROFILEMAN->GetStatsPrefix() + ETT_XML;
}

auto
MillisSince(std::chrono::steady_clock::time_point t) -> long long
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
			 std::chrono::steady_clock::now() - t)
	  .count();
}

/* The same rate string -> rate key conversion ScoresForChart::LoadFromNode
 * uses, so keys found in the xml file compare equal to the loaded ones. */
auto
XmlRateStringToKey(const std::string& rs) -> int
{
	if (rs.size() < 2)
		return 0;
	return 10 * StringToInt(rs.substr(0, 1) + rs.substr(2, 4));
}

/* Keep the session from rotating backups more than once per profile. */
std::set<std::string> g_backedUpThisSession;

} // namespace

auto
DBProfile::DatabasePath(const std::string& profileDir) -> std::string
{
	return ProfileStore::NativePath(
			 FILEMAN->ResolvePath(profileDir + PROFILEMAN->GetStatsPrefix())) +
		   DB_FILENAME;
}

auto
DBProfile::DatabaseExists(const std::string& profileDir) -> bool
{
	return ProfileStore::FileExists(DatabasePath(profileDir));
}

void
DBProfile::Reset()
{
	m_state = State::Database;
	m_reason.clear();
	m_tryXml = false;
	m_owned = false;
}

void
DBProfile::Block(const std::string& reason) const
{
	m_state = State::Blocked;
	m_reason = reason;
	Log()->error("Profile saving is DISABLED for this session to protect "
				 "your data: {}",
				 reason);
}

auto
DBProfile::CanSave(const std::string& dir) const -> bool
{
	if (m_state == State::Blocked)
		return false;
	if (m_state == State::Database && !m_owned) {
		const auto db = DatabasePath(dir);
		if (ProfileStore::FileExists(db)) {
			Block(db + " exists but was not loaded this session; refusing to "
					   "overwrite it");
			return false;
		}
	}
	return true;
}

/* ------------------------------------------------------------------------ */
/* Game objects -> records                                                  */
/* ------------------------------------------------------------------------ */

void
DBProfile::BuildGeneral(const Profile* profile, ProfileStore::GeneralRecord& g)
{
	// Mirrors XMLProfile::SaveEttGeneralDataCreateNode
	g.displayName = profile->GetDisplayNameOrHighScoreName();
	g.lastUsedHighScoreName = profile->m_sLastUsedHighScoreName;
	g.guid = profile->m_sGuid;
	g.sortOrder = SortOrderToString(profile->m_SortOrder);

	auto diff = profile->m_LastDifficulty;
	if (diff < 0 && GAMESTATE != nullptr && GAMESTATE->m_pCurSteps != nullptr)
		// same "force set to current steps" fixup the xml writer does
		diff = GAMESTATE->m_pCurSteps->GetDifficulty();
	g.lastDifficulty =
	  (diff >= 0 && diff < NUM_Difficulty) ? DifficultyToString(diff) : "";
	g.lastStepsType =
	  (profile->m_LastStepsType >= 0 && profile->m_LastStepsType < NUM_StepsType)
		? GAMEMAN->GetStepsTypeInfo(profile->m_LastStepsType).szName
		: "";
	g.lastSong = profile->m_lastSong.ToString();
	g.currentCombo = profile->m_iCurrentCombo;
	g.totalSessions = profile->m_iTotalSessions;
	g.totalSessionSeconds = profile->m_iTotalSessionSeconds;
	g.totalGameplaySeconds = profile->m_iTotalGameplaySeconds;
	g.lastPlayedMachineGuid = profile->m_sLastPlayedMachineGuid;
	g.lastPlayedDate = profile->m_LastPlayedDate.GetString();
	g.lastRankedChartkeyCheck = profile->m_lastRankedChartkeyCheck.GetString();
	g.totalDancePoints = profile->m_iTotalDancePoints;
	g.numToasties = profile->m_iNumToasties;
	g.totalTapsAndHolds = profile->m_iTotalTapsAndHolds;
	g.totalJumps = profile->m_iTotalJumps;
	g.totalHolds = profile->m_iTotalHolds;
	g.totalRolls = profile->m_iTotalRolls;
	g.totalMines = profile->m_iTotalMines;
	g.totalHands = profile->m_iTotalHands;
	g.totalLifts = profile->m_iTotalLifts;
	g.playerRating = profile->m_fPlayerRating;
	g.numTotalSongsPlayed = profile->m_iNumTotalSongsPlayed;
	FOREACH_ENUM(Skillset, ss)
	g.playerSkillsets[ss] = profile->m_fPlayerSkillsets[ss];
	g.defaultModifiers = profile->m_sDefaultModifiers;

	g.hasUserTable = false;
	g.userTableXml.clear();
	if (profile->m_UserTable.IsSet()) {
		auto* L = LUA->Get();
		profile->m_UserTable.PushSelf(L);
		std::unique_ptr<XNode> node(XmlFileUtil::XNodeFromTable(L));
		LUA->Release(L);
		if (node) {
			// XXX: XNodeFromTable returns a root node with the name "Layer".
			node->m_sName = "UserTable";
			g.hasUserTable = true;
			g.userTableXml = XmlFileUtil::GetXML(node.get());
		}
	}
}

void
DBProfile::BuildSnapshot(const Profile* profile,
						 Snapshot& out,
						 std::vector<const HighScore*>* order)
{
	out = Snapshot();
	BuildGeneral(profile, out.general);

	out.favorites.assign(profile->FavoritedCharts.begin(),
						 profile->FavoritedCharts.end());
	out.permaMirrors.assign(profile->PermaMirrorCharts.begin(),
							profile->PermaMirrorCharts.end());

	// Mirrors GoalsForChart::CreateNode / ScoreGoal::CreateNode
	for (const auto& entry : profile->goalmap) {
		const auto& goals = entry.second.goals;
		if (goals.empty())
			continue;
		const auto& ck = goals[0].chartkey;
		for (const auto& sg : goals) {
			ProfileStore::GoalRecord r;
			r.chartKey = ck;
			r.rate = sg.rate;
			r.percent = sg.percent;
			r.priority = sg.priority;
			r.achieved = sg.achieved;
			r.timeAssigned = sg.timeassigned.GetString();
			if (sg.achieved) {
				r.timeAchieved = sg.timeachieved.GetString();
				r.scoreKey = sg.scorekey;
			}
			r.comment = sg.comment;
			out.goals.push_back(std::move(r));
		}
	}

	// Mirrors XMLProfile::SavePlaylistsCreateNode / Playlist::CreateNode
	for (const auto& entry : profile->allplaylists) {
		if (entry.first.empty() || entry.first == "Favorites")
			continue;
		const auto& pl = entry.second;
		ProfileStore::PlaylistRecord r;
		r.name = pl.name;
		for (const auto& ch : pl.chartlist) {
			ProfileStore::PlaylistChartRecord c;
			c.chartKey = ch.key;
			c.pack = ch.lastpack;
			c.song = ch.lastsong;
			c.difficulty = DifficultyToString(ch.lastdiff);
			c.rate = ch.rate;
			r.charts.push_back(std::move(c));
		}
		r.courseRuns = pl.courseruns;
		out.playlists.push_back(std::move(r));
	}

	// Mirrors ScoreManager::CreateNode and friends, including pruning scores
	// at or below the MinPercentToSaveScores preference
	auto* pscores = SCOREMAN->GetProfileScores(profile->m_sProfileID);
	for (const auto& chartPair : *pscores) {
		const auto& ck = chartPair.first;
		bool chartHasScores = false;
		for (const auto& ratePair : chartPair.second.ScoresByRate) {
			for (const auto& scorePair : ratePair.second.scores) {
				const auto& hs = scorePair.second;
				if (!(hs.GetWifeScore() > SCOREMAN->minpercent))
					continue;
				ProfileStore::ScoreRecord r;
				hs.ToRecord(r);
				r.chartKey = ck;
				r.rateKey = ratePair.first;
				out.scores.push_back(std::move(r));
				if (order != nullptr)
					order->push_back(&hs);
				chartHasScores = true;
			}
		}
		if (chartHasScores) {
			auto loot = chartPair.second.ch;
			loot.FromKey(ck);
			out.charts.push_back({ ck,
								   loot.lastpack,
								   loot.lastsong,
								   DifficultyToString(loot.lastdiff) });
		}
	}
}

/* ------------------------------------------------------------------------ */
/* Records -> game objects                                                  */
/* ------------------------------------------------------------------------ */

void
DBProfile::ApplyGeneral(const ProfileStore::GeneralRecord& g, Profile* p)
{
	// Mirrors XMLProfile::LoadEttGeneralDataFromNode
	p->m_sDisplayName = g.displayName;
	p->m_sLastUsedHighScoreName = g.lastUsedHighScoreName;
	p->m_sGuid = g.guid;
	p->m_SortOrder = StringToSortOrder(g.sortOrder);
	p->m_LastDifficulty = StringToDifficulty(g.lastDifficulty);
	p->m_LastStepsType = GAMEMAN->StringToStepsType(g.lastStepsType);
	p->m_lastSong.LoadFromString(g.lastSong.c_str());
	p->m_iCurrentCombo = g.currentCombo;
	p->m_iTotalSessions = g.totalSessions;
	p->m_iTotalSessionSeconds = g.totalSessionSeconds;
	p->m_iTotalGameplaySeconds = g.totalGameplaySeconds;
	p->m_sLastPlayedMachineGuid = g.lastPlayedMachineGuid;
	p->m_LastPlayedDate.FromString(g.lastPlayedDate);
	p->m_lastRankedChartkeyCheck.FromString(g.lastRankedChartkeyCheck);
	p->m_iTotalDancePoints = g.totalDancePoints;
	p->m_iNumToasties = g.numToasties;
	p->m_iTotalTapsAndHolds = g.totalTapsAndHolds;
	p->m_iTotalJumps = g.totalJumps;
	p->m_iTotalHolds = g.totalHolds;
	p->m_iTotalRolls = g.totalRolls;
	p->m_iTotalMines = g.totalMines;
	p->m_iTotalHands = g.totalHands;
	p->m_iTotalLifts = g.totalLifts;
	p->m_fPlayerRating = g.playerRating;
	p->m_iNumTotalSongsPlayed = g.numTotalSongsPlayed;
	FOREACH_ENUM(Skillset, ss)
	p->m_fPlayerSkillsets[ss] = g.playerSkillsets[ss];
	p->m_sDefaultModifiers = g.defaultModifiers;

	auto* L = LUA->Get();
	bool made = false;
	if (g.hasUserTable) {
		XNode node;
		std::string err;
		XmlFileUtil::Load(&node, g.userTableXml, err);
		if (err.empty()) {
			LuaHelpers::CreateTableFromXNode(L, &node);
			made = true;
		} else {
			Log()->error("Could not parse the profile's UserTable ({}); "
						 "using an empty one",
						 err);
		}
	}
	// If we have custom data, load it. Otherwise, make a blank table.
	if (!made)
		lua_newtable(L);
	p->m_UserTable.SetFromStack(L);
	LUA->Release(L);
}

void
DBProfile::ApplySnapshot(const Snapshot& snap, Profile* p)
{
	// Same order and side effects as XMLProfile::LoadEttXmlFromNode
	ApplyGeneral(snap.general, p);

	if (!snap.favorites.empty()) {
		for (const auto& ck : snap.favorites)
			p->FavoritedCharts.emplace(ck);
		SONGMAN->SetFavoritedStatus(p->FavoritedCharts);
		SONGMAN->MakePlaylistFromFavorites(p->FavoritedCharts,
										   p->allplaylists);
	}

	if (!snap.permaMirrors.empty()) {
		for (const auto& ck : snap.permaMirrors)
			p->PermaMirrorCharts.emplace(ck);
		SONGMAN->SetPermaMirroredStatus(p->PermaMirrorCharts);
	}

	for (const auto& r : snap.goals) {
		// Mirrors ScoreGoal::LoadFromNode
		ScoreGoal sg;
		sg.rate = r.rate;
		sg.oldrate = sg.rate;
		sg.percent = r.percent;
		if (sg.percent > 1.F)
			sg.percent /= 100.F;
		sg.oldpercent = sg.percent;
		sg.priority = r.priority;
		sg.achieved = r.achieved;
		sg.timeassigned.FromString(r.timeAssigned);
		if (sg.achieved) {
			sg.timeachieved.FromString(r.timeAchieved);
			sg.scorekey = r.scoreKey;
		}
		sg.comment = r.comment;
		sg.chartkey = r.chartKey;
		p->goalmap[r.chartKey].Add(sg);
	}

	for (const auto& r : snap.playlists) {
		// Mirrors Playlist::LoadFromNode / Chart::LoadFromNode
		Playlist pl;
		pl.name = r.name;
		for (const auto& c : r.charts) {
			Chart ch;
			ch.lastpack = c.pack;
			ch.lastsong = c.song;
			ch.lastdiff = StringToDifficulty(c.difficulty);
			ch.rate = c.rate;
			ch.key = c.chartKey;
			// check if this chart is loaded and overwrite any last-seen
			// values with updated ones
			ch.FromKey(ch.key);
			pl.chartlist.emplace_back(ch);
		}
		pl.courseruns = r.courseRuns;
		p->allplaylists.emplace(pl.name, pl);
		SONGMAN->activeplaylist = pl.name;
	}

	SCOREMAN->LoadFromRecords(snap.charts, snap.scores, p->m_sProfileID);
}

/* ------------------------------------------------------------------------ */
/* Loading                                                                  */
/* ------------------------------------------------------------------------ */

auto
DBProfile::LoadFromDir(const std::string& dir, Profile* profile)
  -> ProfileLoadResult
{
	m_tryXml = false;
	const auto db = DatabasePath(dir);
	const auto t0 = std::chrono::steady_clock::now();

	Snapshot snap;
	const auto r = ProfileStore::Read(db, snap);
	switch (r.status) {
		case ProfileStore::Status::Ok: {
			ApplySnapshot(snap, profile);
			Log()->info("Loaded profile database {} ({} scores) in {}ms",
						db,
						snap.scores.size(),
						MillisSince(t0));
			m_owned = true;
			MakeSessionBackup(db);

			// Warn if an older game version has written Etterna.xml since
			const auto xml =
			  ProfileStore::NativePath(FILEMAN->ResolvePath(XmlVirtualPath(dir)));
			std::error_code e1;
			std::error_code e2;
			namespace fs = ghc::filesystem;
			if (ProfileStore::FileExists(xml) &&
				fs::last_write_time(fs::u8path(xml), e1) >
				  fs::last_write_time(fs::u8path(db), e2) &&
				!e1 && !e2) {
				Log()->warn(
				  "{} is newer than {}. It was probably written by an older "
				  "version of Etterna; anything saved there since the "
				  "conversion is NOT included in the database (the xml file "
				  "is left untouched)",
				  xml,
				  db);
			}
			return ProfileLoadResult_Success;
		}
		case ProfileStore::Status::Missing:
			m_tryXml = true;
			return ProfileLoadResult_FailedNoProfile;
		case ProfileStore::Status::Corrupt:
			return RecoverFromCorruption(dir, profile, r.message);
		case ProfileStore::Status::TooNew:
			Block(db + ": " + r.message +
				  ". It was written by a newer version of Etterna; update "
				  "the game to use this profile.");
			return ProfileLoadResult_FailedTampered;
		default:
			Block("could not read " + db + ": " + r.message);
			return ProfileLoadResult_FailedTampered;
	}
}

auto
DBProfile::RecoverFromCorruption(const std::string& dir,
								 Profile* profile,
								 const std::string& why) -> ProfileLoadResult
{
	const auto db = DatabasePath(dir);
	Log()->error("Profile database {} is damaged: {}", db, why);

	// Never delete it: move it out of the way so it can be recovered by hand
	const auto quarantine = db + ".corrupt-" + NowStamp();
	if (!ProfileStore::RenameFile(db, quarantine)) {
		Block("profile database " + db +
			  " is damaged and could not be moved aside");
		return ProfileLoadResult_FailedTampered;
	}
	if (ProfileStore::FileExists(db + "-journal"))
		ProfileStore::RenameFile(db + "-journal", quarantine + "-journal");
	Log()->error("Damaged database kept as {}", quarantine);

	for (int i = 1; i <= NUM_ROTATING_BACKUPS; ++i) {
		const auto bak = BackupPath(db, i);
		Snapshot snap;
		const auto r = ProfileStore::Read(bak, snap);
		if (!r.ok()) {
			if (r.status != ProfileStore::Status::Missing)
				Log()->warn("Backup {} is not usable: {}", bak, r.message);
			continue;
		}
		const auto copy = ProfileStore::BackupTo(bak, db);
		if (!copy.ok()) {
			Block("could not restore backup " + bak + ": " + copy.message);
			return ProfileLoadResult_FailedTampered;
		}
		Snapshot restored;
		const auto rr = ProfileStore::Read(db, restored);
		if (!rr.ok()) {
			Block("restored backup " + bak + " failed to load: " + rr.message);
			return ProfileLoadResult_FailedTampered;
		}
		ApplySnapshot(restored, profile);
		Log()->error("Restored profile from backup {} ({} scores). Anything "
					 "saved after that backup was made may be missing; the "
					 "damaged file is kept as {}",
					 bak,
					 restored.scores.size(),
					 quarantine);
		m_owned = true;
		// Give the next launch a fresh backup set based on this good copy
		MakeSessionBackup(db);
		return ProfileLoadResult_Success;
	}

	Log()->error("No usable backup of {} was found", db);
	m_tryXml = true;
	return ProfileLoadResult_FailedTampered;
}

void
DBProfile::MakeSessionBackup(const std::string& dbPath)
{
	if (g_backedUpThisSession.count(dbPath) != 0)
		return;
	g_backedUpThisSession.insert(dbPath);

	ProfileStore::RemoveDatabaseFiles(BackupPath(dbPath, NUM_ROTATING_BACKUPS));
	for (int i = NUM_ROTATING_BACKUPS - 1; i >= 1; --i) {
		const auto from = BackupPath(dbPath, i);
		if (ProfileStore::FileExists(from))
			ProfileStore::RenameFile(from, BackupPath(dbPath, i + 1));
	}
	const auto r = ProfileStore::BackupTo(dbPath, BackupPath(dbPath, 1));
	if (!r.ok())
		Log()->warn("Could not back up profile database {}: {}",
					dbPath,
					r.message);
}

/* ------------------------------------------------------------------------ */
/* Migration from Etterna.xml                                               */
/* ------------------------------------------------------------------------ */

auto
DBProfile::VerifyMigration(const std::string& dir,
						   const Profile* profile,
						   const Snapshot& written,
						   const Snapshot& readBack,
						   const std::vector<const HighScore*>& order)
  -> std::string
{
	// 1. The database returns exactly what we wrote
	auto d = ProfileStore::Diff(written, readBack);
	if (!d.empty())
		return "database read back differently: " + d;

	// 2. Every score, rebuilt from the database, serializes to exactly the
	// same Etterna.xml node as the score loaded from the xml
	if (readBack.scores.size() != order.size())
		return "score count mismatch";
	for (size_t i = 0; i < order.size(); ++i) {
		HighScore rebuilt;
		rebuilt.FromRecord(readBack.scores[i]);
		rebuilt.SetMusicRate(order[i]->GetMusicRate());
		const std::unique_ptr<XNode> a(order[i]->CreateEttNode());
		const std::unique_ptr<XNode> b(rebuilt.CreateEttNode());
		const auto xa = XmlFileUtil::GetXML(a.get());
		const auto xb = XmlFileUtil::GetXML(b.get());
		if (xa != xb)
			return "score " + readBack.scores[i].scoreKey +
				   " differs after conversion:\n" + xa + "\nvs\n" + xb;
	}

	// 3. General data survives being applied to a profile and rebuilt
	{
		Profile tmp;
		ApplyGeneral(readBack.general, &tmp);
		ProfileStore::GeneralRecord again;
		BuildGeneral(&tmp, again);
		d = ProfileStore::Diff(written.general, again);
		if (!d.empty())
			return "general data differs after conversion: " + d;
	}

	// 4. The UserTable text parses back to the same thing
	if (readBack.general.hasUserTable) {
		XNode node;
		std::string err;
		XmlFileUtil::Load(&node, readBack.general.userTableXml, err);
		if (!err.empty())
			return "UserTable does not parse: " + err;
		if (XmlFileUtil::GetXML(&node) != readBack.general.userTableXml)
			return "UserTable changed after a parse round trip";
	}

	// 5. Independently of the code above, compare with what is actually in
	// the Etterna.xml file on disk
	XNode xml;
	if (!XmlFileUtil::LoadFromFileShowErrors(xml, XmlVirtualPath(dir)))
		return "could not re-read Etterna.xml for verification";

	// scores: (chartkey, rate key, scorekey) for every score that the xml
	// writer would keep
	using Key = std::tuple<std::string, int, std::string>;
	std::set<Key> fileScores;
	std::set<Key> dbScores;
	const auto* ps = xml.GetChild("PlayerScores");
	if (ps != nullptr) {
		FOREACH_CONST_Child(ps, chart)
		{
			std::string ck;
			chart->GetAttrValue("Key", ck);
			FOREACH_CONST_Child(chart, at)
			{
				std::string rs;
				at->GetAttrValue("Rate", rs);
				const auto rate = XmlRateStringToKey(rs);
				FOREACH_CONST_Child(at, sc)
				{
					std::string sk;
					sc->GetAttrValue("Key", sk);
					float wife = 0.F;
					sc->GetChildValue("WifeScore", wife);
					if (wife > SCOREMAN->minpercent)
						fileScores.emplace(ck, rate, sk);
				}
			}
		}
	}
	for (const auto& s : readBack.scores)
		dbScores.emplace(s.chartKey, s.rateKey, s.scoreKey);
	if (fileScores != dbScores) {
		for (const auto& k : fileScores)
			if (dbScores.count(k) == 0)
				return "score " + std::get<2>(k) + " on chart " +
					   std::get<0>(k) + " is in Etterna.xml but not in the "
										"database";
		for (const auto& k : dbScores)
			if (fileScores.count(k) == 0)
				return "score " + std::get<2>(k) + " on chart " +
					   std::get<0>(k) + " is in the database but not in "
										"Etterna.xml";
	}

	auto childNames = [&](const char* name) {
		std::set<std::string> out;
		const auto* n = xml.GetChild(name);
		if (n != nullptr) {
			FOREACH_CONST_Child(n, c) out.insert(c->GetName());
		}
		return out;
	};
	if (childNames("Favorites") != std::set<std::string>(
									 readBack.favorites.begin(),
									 readBack.favorites.end()))
		return "favorites differ from Etterna.xml";
	if (childNames("PermaMirror") != std::set<std::string>(
									   readBack.permaMirrors.begin(),
									   readBack.permaMirrors.end()))
		return "permamirrors differ from Etterna.xml";

	size_t fileGoals = 0;
	if (const auto* goals = xml.GetChild("ScoreGoals")) {
		FOREACH_CONST_Child(goals, cg)
		{
			FOREACH_CONST_Child(cg, sg) ++fileGoals;
		}
	}
	if (fileGoals != readBack.goals.size())
		return "goal count differs from Etterna.xml (" +
			   std::to_string(fileGoals) + " vs " +
			   std::to_string(readBack.goals.size()) + ")";

	std::map<std::string, size_t> filePlaylists;
	if (const auto* pls = xml.GetChild("Playlists")) {
		FOREACH_CONST_Child(pls, pl)
		{
			std::string name;
			pl->GetAttrValue("Name", name);
			size_t n = 0;
			if (const auto* cl = pl->GetChild("Chartlist")) {
				FOREACH_CONST_Child(cl, c)++ n;
			}
			filePlaylists.emplace(name, n); // first one wins, like the loader
		}
	}
	std::map<std::string, size_t> dbPlaylists;
	for (const auto& pl : readBack.playlists)
		dbPlaylists.emplace(pl.name, pl.charts.size());
	// the in-memory "Favorites" playlist is generated, never saved
	filePlaylists.erase("Favorites");
	filePlaylists.erase("");
	if (filePlaylists != dbPlaylists)
		return "playlists differ from Etterna.xml";

	(void)profile;
	return {};
}

auto
DBProfile::MigrateFromXml(const std::string& dir, Profile* profile) -> bool
{
	const auto db = DatabasePath(dir);
	const auto tmp = db + ".migrating";
	const auto failedCopy = db + ".migration-failed";
	const auto t0 = std::chrono::steady_clock::now();

	auto fail = [&](const std::string& why) {
		ProfileStore::RemoveDatabaseFiles(failedCopy);
		if (ProfileStore::FileExists(tmp))
			ProfileStore::RenameFile(tmp, failedCopy);
		ProfileStore::RemoveDatabaseFiles(tmp);
		m_state = State::XmlFallback;
		m_reason = why;
		Log()->error("Could not convert {} to {}: {}. The profile will keep "
					 "using Etterna.xml. Nothing was changed or lost.",
					 XmlVirtualPath(dir),
					 db,
					 why);
		return false;
	};

	if (ProfileStore::FileExists(db))
		return fail("a database already exists");

	Log()->info("Converting {} to {}", XmlVirtualPath(dir), db);
	ProfileStore::RemoveDatabaseFiles(tmp);

	Snapshot written;
	std::vector<const HighScore*> order;
	BuildSnapshot(profile, written, &order);

	auto w = ProfileStore::Write(tmp, written);
	if (!w.ok())
		return fail("write failed: " + w.message);

	Snapshot readBack;
	auto r = ProfileStore::Read(tmp, readBack);
	if (!r.ok())
		return fail("read back failed: " + r.message);

	const auto err = VerifyMigration(dir, profile, written, readBack, order);
	if (!err.empty())
		return fail("verification failed: " + err);

	if (!ProfileStore::RenameFile(tmp, db))
		return fail("could not rename the new database into place");
	ProfileStore::RemoveDatabaseFiles(tmp);

	auto check = ProfileStore::Check(db);
	if (!check.ok()) {
		// Should be impossible; move it aside rather than use it
		ProfileStore::RemoveDatabaseFiles(failedCopy);
		ProfileStore::RenameFile(db, failedCopy);
		return fail("final check failed: " + check.message);
	}

	m_state = State::Database;
	m_reason.clear();
	m_owned = true;
	MakeSessionBackup(db);
	Log()->info("Converted profile to {} in {}ms: {} scores, {} favorites, "
				"{} goals, {} playlists. Etterna.xml was left untouched as a "
				"backup.",
				db,
				MillisSince(t0),
				readBack.scores.size(),
				readBack.favorites.size(),
				readBack.goals.size(),
				readBack.playlists.size());
	return true;
}

/* ------------------------------------------------------------------------ */
/* Saving                                                                   */
/* ------------------------------------------------------------------------ */

auto
DBProfile::SaveToDir(const std::string& dir, const Profile* profile) const
  -> bool
{
	if (!CanSave(dir)) {
		Log()->error("Not saving profile {}: {}", dir, m_reason);
		return false;
	}
	ASSERT(m_state == State::Database);

	const auto t0 = std::chrono::steady_clock::now();
	const auto db = DatabasePath(dir);
	FILEMAN->CreateDir(dir + PROFILEMAN->GetStatsPrefix());

	SCOREMAN->SetAllTopScores(profile->m_sProfileID);
	Snapshot snap;
	BuildSnapshot(profile, snap, nullptr);

	// Nothing in normal play removes scores. If this save would, keep a
	// copy of the database as it was first.
	const auto existing = ProfileStore::CountScores(db);
	if (existing > static_cast<int64_t>(snap.scores.size())) {
		const auto keep = db + ".before-score-removal-" + NowStamp();
		Log()->warn("Saving profile would reduce the number of scores from "
					"{} to {}; keeping a copy of the previous database as {}",
					existing,
					snap.scores.size(),
					keep);
		const auto b = ProfileStore::BackupTo(db, keep);
		if (!b.ok()) {
			Log()->error("Could not keep a copy ({}); not saving", b.message);
			return false;
		}
	}

	const auto r = ProfileStore::Write(db, snap);
	if (!r.ok()) {
		Log()->error("Saving profile database {} failed: {}. The previous "
					 "save is unchanged.",
					 db,
					 r.message);
		return false;
	}
	m_owned = true;
	Log()->info("Saved profile database {} ({} scores) in {}ms",
				db,
				snap.scores.size(),
				MillisSince(t0));
	return true;
}
