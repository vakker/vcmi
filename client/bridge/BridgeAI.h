/*
 * BridgeAI.h, part of the onemoreturn bridge for VCMI
 *
 * An adventure AI whose moves come over the bridge port: a program attached
 * to its colour plays it. Battles go to the configured battle AI.
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "BridgeSnapshot.h"

#include "../../lib/ResourceSet.h"
#include "../../lib/callback/CAdventureAI.h"

class CArtifact;
class CClient;
class CGameState;
class CSpell;

namespace bridge
{
/// Called once an action is over, with its result or the error that stopped it.
using Reply = std::function<void(const JsonNode & result, const std::optional<RequestError> & error)>;

class BridgeAI final : public CAdventureAI
{
public:
	explicit BridgeAI(CClient & client);
	~BridgeAI() override;

	/// Queue an action for the worker thread. Any thread.
	void submit(const std::string & method, const JsonNode & params, Reply reply);
	/// The questions waiting for an answer, with their current stock, armies and rates. Any thread
	/// that holds the game state.
	JsonNode openQuestions(const CCallback & view) const;
	/// A message from the server, kept while an action runs. Any thread.
	void serverMessage(const std::string & text);

	std::string getBattleAIName() const override;
	void initGameInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CCallback> CB) override;
	void finish() override;

	void yourTurn(QuestionID questionID) override;
	void heroGotLevel(const CGHeroInstance * hero, PrimarySkill pskill, const std::vector<SecondarySkill> & skills, bool moreLevelsFollow, QuestionID questionID) override;
	void commanderGotLevel(const CCommanderInstance * commander, std::vector<ui32> skills, bool moreLevelsFollow, QuestionID questionID) override;
	void showInfoDialog(EInfoWindowMode type, const std::string & text, const std::vector<Component> & components, int soundID) override;
	void showBlockingDialog(const std::string & text, const std::vector<Component> & components, QuestionID questionID, const int soundID, bool selection, bool cancel, bool safeToAutoaccept) override;
	void showGarrisonDialog(const CArmedInstance * up, const CGHeroInstance * down, QuestionID questionID, const MetaString & customTitle) override;
	void showTeleportDialog(const CGHeroInstance * hero, TeleportChannelID channel, TTeleportExitsList exits, bool impassable, QuestionID questionID) override;
	void showMapObjectSelectDialog(QuestionID questionID, const Component & icon, const MetaString & title, const MetaString & description, const std::vector<ObjectInstanceID> & objects) override;
	void heroExchangeStarted(ObjectInstanceID hero1, ObjectInstanceID hero2, QuestionID questionID) override;
	void showRecruitmentDialog(const CGDwelling * dwelling, const CArmedInstance * dst, int level, QuestionID questionID) override;
	void showMarketWindow(const IMarket * market, const CGHeroInstance * visitor, QuestionID questionID) override;
	void showUniversityWindow(const IMarket * market, const CGHeroInstance * visitor, QuestionID questionID) override;
	void showTavernWindow(const CGObjectInstance * object, const CGHeroInstance * visitor, QuestionID questionID) override;
	void showWorldViewEx(const std::vector<ObjectPosInfo> & objectPositions, bool showTerrain) override;
	std::optional<BattleAction> makeSurrenderRetreatDecision(const BattleID & battleID, const BattleStateInfoForRetreat & battleState) override;

	void heroVisit(const CGHeroInstance * visitor, const CGObjectInstance * visitedObj, bool start) override;
	void playerBlocked(int reason, bool start) override;
	void battleStart(const BattleID & battleID, const CCreatureSet * army1, const CCreatureSet * army2, int3 tile, const CGHeroInstance * hero1, const CGHeroInstance * hero2, BattleSide side, bool replayAllowed) override;
	void battleEnd(const BattleID & battleID, const BattleResult * br, QuestionID questionID) override;
	void battleEnded() override;
	void requestSent(const CPackForServer * pack, int requestID) override;
	void requestRealized(PackageApplied * pa) override;
	void questionResolved(QuestionID questionID) override;

private:
	enum class BattleState
	{
		NONE,
		UPCOMING,
		ONGOING,
		ENDING
	};

	struct Job
	{
		std::string method;
		JsonNode params;
		Reply reply;
	};

	/// Where the bridge AI stands while one action runs.
	struct Action
	{
		int battlesBefore = 0;
		ResourceSet resourcesBefore;
	};

	CClient & client;
	std::shared_ptr<CGameState> liveState;
	/// The client's callback for this player; never waits for the server.
	std::shared_ptr<CCallback> cb;
	/// The worker's callback; each request waits until the server has applied it.
	std::shared_ptr<CCallback> act;

	mutable std::mutex mx;
	std::condition_variable changed;
	std::deque<Job> jobs;
	bool stopping = false;
	std::map<QuestionID, JsonNode> questions;
	BattleState battle = BattleState::NONE;
	int battlesStarted = 0;
	std::vector<ObjectInstanceID> visits;
	std::map<int, bool> realized;
	int lastSent = 0;
	std::string lastSentType;
	bool collecting = false;
	std::vector<std::string> messages;
	JsonVector shown;
	/// What a View Air or View Earth cast showed, while an action runs.
	std::optional<JsonVector> viewed;

	std::thread worker;
	std::thread::id workerID;

	/// False while a replay plays recorded packs through the client.
	bool live() const;
	void ask(QuestionID questionID, JsonNode question);
	void stopWorker();
	void work();
	JsonNode run(const std::string & method, const JsonNode & params);

	Action begin();
	void settle(Action & action);
	void barrier();
	/// Why the last request of the action failed, or nothing. Needs mx.
	std::optional<std::string> failure() const;
	/// True when the two armies may exchange stacks, by the rule of CGameHandler::isAllowedExchange.
	bool together(const CArmedInstance * first, const CArmedInstance * second) const;
	JsonNode outcome(const Action & action);
	JsonNode perform(const std::function<void()> & request);

	void requireTurn() const;
	const CGHeroInstance * ownHero(const JsonNode & id) const;
	const CGTownInstance * ownTown(const JsonNode & id) const;
	const CArmedInstance * ownArmy(const JsonNode & id) const;

	JsonNode answer(const JsonNode & params);
	JsonNode moveHero(const JsonNode & params);
	JsonNode endTurn();
	JsonNode build(const JsonNode & params);
	JsonNode recruit(const JsonNode & params);
	JsonNode recruitHero(const JsonNode & params);
	JsonNode moveStack(const JsonNode & params);
	JsonNode upgrade(const JsonNode & params);
	JsonNode swapGarrison(const JsonNode & params);
	JsonNode dismissHero(const JsonNode & params);
	JsonNode trade(const JsonNode & params);
	JsonNode buyArtifact(const JsonNode & params);
	JsonNode buyInTown(const CGHeroInstance * hero, const CArtifact * artifact);
	JsonNode buyAtMarket(const CGHeroInstance * hero, const CArtifact * artifact, const JsonNode & marketParam);
	JsonNode moveArtifact(const JsonNode & params);
	JsonNode castSpell(const JsonNode & params);
	/// The map position cast_spell sends for a spell (invalid for a spell without a target); throws RequestError
	/// when the target is missing, out of sight, out of range or invalid.
	int3 spellTarget(const CGHeroInstance * hero, const CSpell * spell, const JsonNode & params) const;
	JsonNode cheat(const JsonNode & params);
};
}
