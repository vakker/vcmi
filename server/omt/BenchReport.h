/*
 * BenchReport.h, part of the onemoreturn harness for VCMI
 *
 * Results of a benchmark game: with --bench-out DIR, the server writes
 * DIR/statistics.csv (VCMI's own statistics, all players) and DIR/result.json
 * (who won, lost or was still playing, and on which day) once no player is
 * left in the game, and DIR/turns.csv (the wall time of every player's turn).
 * --max-days N ends the game for everyone after day N.
 * --seed N fixes the server seed. The client puts all three in session/omt.
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../../lib/constants/EntityIdentifiers.h"

#include <chrono>

struct PlayerEndsGame;
class CGameHandler;

namespace omt
{

class BenchReport
{
public:
	/// The last day to play (session/omt/maxDays), or 0 for no cap.
	static int maxDays();

	/// The server seed asked for (session/omt/seed), or 0 for a random one.
	static si64 seed();

	/// Record a player's end of game, sent as this pack. Writes the files once
	/// no player is left in the game.
	void playerEnded(const CGameHandler & gh, const PlayerEndsGame & pack);

	/// The game ends because the day cap was reached.
	void markDayCap();

	/// A player's turn starts or ends, as the server's turn order runs it.
	/// Their wall time goes to DIR/turns.csv and result.json.
	void turnStarted(const CGameHandler & gh, PlayerColor player);
	void turnEnded(PlayerColor player);

private:
	struct PlayerResult
	{
		std::string result;
		int day;
	};

	struct Turn
	{
		int day;
		PlayerColor player;
		double seconds;
	};

	struct OpenTurn
	{
		int day;
		std::chrono::steady_clock::time_point start;
	};

	void write(const CGameHandler & gh);

	std::map<PlayerColor, PlayerResult> results;
	std::map<PlayerColor, OpenTurn> openTurns;
	std::vector<Turn> turns;
	bool dayCap = false;
	bool written = false;
};

}
