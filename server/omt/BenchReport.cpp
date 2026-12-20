/*
 * BenchReport.cpp, part of the onemoreturn harness for VCMI
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "BenchReport.h"

#include "../CGameHandler.h"

#include "../../lib/CConfigHandler.h"
#include "../../lib/CPlayerState.h"
#include "../../lib/GameLibrary.h"
#include "../../lib/StartInfo.h"
#include "../../lib/gameState/CGameState.h"
#include "../../lib/gameState/GameStatistics.h"
#include "../../lib/json/JsonNode.h"
#include "../../lib/networkPacks/PacksForClient.h"

namespace omt
{

namespace
{

const JsonNode & options()
{
	return settings["session"]["omt"];
}

std::string resultName(const EVictoryLossCheckResult & result)
{
	if(result.victory())
		return "won";
	if(result.loss())
		return "lost";
	return "unfinished";
}

bool writeFile(const boost::filesystem::path & path, const std::string & text)
{
	// Write beside the target and rename, so a reader never sees half a file.
	const boost::filesystem::path partial = path.string() + ".partial";
	{
		std::ofstream file(partial.c_str(), std::ios::binary | std::ios::trunc);
		file << text;
		if(!file.good())
		{
			logGlobal->error("Bench: cannot write %s", partial.string());
			return false;
		}
	}
	boost::system::error_code error;
	boost::filesystem::rename(partial, path, error);
	if(error)
	{
		logGlobal->error("Bench: cannot rename %s: %s", partial.string(), error.message());
		return false;
	}
	return true;
}

}

int BenchReport::maxDays()
{
	return static_cast<int>(options()["maxDays"].Integer());
}

si64 BenchReport::seed()
{
	return options()["seed"].Integer();
}

void BenchReport::playerEnded(const CGameHandler & gh, const PlayerEndsGame & pack)
{
	if(written || options()["benchOut"].String().empty())
		return;

	results[pack.player] = {resultName(pack.victoryLossCheckResult), gh.gameState().getCalendar().getCurrentDay()};

	for(const auto & player : gh.gameState().players)
	{
		if(player.second.status == EPlayerStatus::INGAME)
			return;
	}
	write(gh);
}

void BenchReport::markDayCap()
{
	dayCap = true;
}

void BenchReport::turnStarted(const CGameHandler & gh, PlayerColor player)
{
	if(written || options()["benchOut"].String().empty())
		return;

	openTurns[player] = {gh.gameState().getCalendar().getCurrentDay(), std::chrono::steady_clock::now()};
}

void BenchReport::turnEnded(PlayerColor player)
{
	const auto found = openTurns.find(player);
	if(found == openTurns.end())
		return;

	const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - found->second.start;
	turns.push_back({found->second.day, player, elapsed.count()});
	openTurns.erase(found);
}

void BenchReport::write(const CGameHandler & gh)
{
	written = true;

	const boost::filesystem::path dir(options()["benchOut"].String());
	boost::system::error_code error;
	boost::filesystem::create_directories(dir, error);
	if(error)
	{
		logGlobal->error("Bench: cannot create %s: %s", dir.string(), error.message());
		return;
	}

	// The daily rows, then one final row per player as the game stands now.
	StatisticDataSet statistics = *gh.statistics;
	gh.addStatistics(statistics);
	if(!writeFile(dir / "statistics.csv", statistics.toCsv(";", LIBRARY->staticTexts())))
		return;

	// A turn the game's end cut off counts up to now.
	while(!openTurns.empty())
		turnEnded(openTurns.begin()->first);

	std::ostringstream turnRows;
	turnRows << "Day;Player;Seconds\r\n";
	for(const auto & turn : turns)
		turnRows << turn.day << ';' << turn.player.toString() << ';' << boost::str(boost::format("%.3f") % turn.seconds) << "\r\n";
	if(!writeFile(dir / "turns.csv", turnRows.str()))
		return;

	const int today = gh.gameState().getCalendar().getCurrentDay();
	bool anyWon = false;
	JsonNode players;
	for(const auto & player : gh.gameState().players)
	{
		if(!player.first.isValidPlayer())
			continue;

		JsonNode entry;
		entry["color"].String() = player.first.toString();
		const auto found = results.find(player.first);
		if(found != results.end())
		{
			entry["result"].String() = found->second.result;
			entry["day"].Integer() = found->second.day;
		}
		else
		{
			// Ended without a pack seen here: go by the state the game holds.
			const auto status = player.second.status;
			entry["result"].String() = status == EPlayerStatus::WINNER ? "won" : (status == EPlayerStatus::LOSER ? "lost" : "unfinished");
			entry["day"].Integer() = today;
		}
		anyWon |= entry["result"].String() == "won";

		si64 turnCount = 0;
		double turnSeconds = 0;
		double turnSecondsMax = 0;
		for(const auto & turn : turns)
		{
			if(turn.player != player.first)
				continue;
			++turnCount;
			turnSeconds += turn.seconds;
			turnSecondsMax = std::max(turnSecondsMax, turn.seconds);
		}
		entry["turns"].Integer() = turnCount;
		entry["turn_seconds"].Float() = turnSeconds;
		entry["turn_seconds_max"].Float() = turnSecondsMax;
		players.Vector().push_back(entry);
	}

	JsonNode root;
	root["version"].Integer() = 1;
	const std::string & testmap = settings["session"]["testmap"].String();
	const std::string & randomMap = options()["randomMap"]["template"].String();
	if(!randomMap.empty())
	{
		root["map"].String() = "random: " + randomMap;
		root["random_map"] = options()["randomMap"];
	}
	else
		root["map"].String() = testmap.empty() ? gh.gameState().getStartInfo()->mapname : testmap;
	root["seed"].Integer() = seed();
	root["ended_by"].String() = dayCap ? "day_cap" : (anyWon ? "victory" : "no_players");
	root["day"].Integer() = today;
	root["players"] = players;

	if(writeFile(dir / "result.json", root.toString()))
		logGlobal->info("Bench: day %d, %s; wrote %s", today, root["ended_by"].String(), dir.string());
}

}
