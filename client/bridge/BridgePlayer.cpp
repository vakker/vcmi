/*
 * BridgePlayer.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "BridgePlayer.h"

#include "Bridge.h"

#include "../Client.h"
#include "../GameInstance.h"

#include "../../lib/CConfigHandler.h"
#include "../../lib/CCreatureHandler.h"
#include "../../lib/CPlayerState.h"
#include "../../lib/CSkillHandler.h"
#include "../../lib/CThreadHelper.h"
#include "../../lib/GameLibrary.h"
#include "../../lib/UnlockGuard.h"
#include "../../lib/battle/BattleAction.h"
#include "../../lib/entities/artifact/ArtifactUtils.h"
#include "../../lib/entities/artifact/CArtHandler.h"
#include "../../lib/entities/artifact/CArtifact.h"
#include "../../lib/entities/building/CBuilding.h"
#include "../../lib/entities/faction/CFaction.h"
#include "../../lib/entities/faction/CTown.h"
#include "../../lib/entities/hero/CHero.h"
#include "../../lib/gameState/CGameState.h"
#include "../../lib/mapObjects/CGDwelling.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/mapObjects/CGTownInstance.h"
#include "../../lib/mapObjects/IMarket.h"
#include "../../lib/mapObjects/army/CCommanderInstance.h"
#include "../../lib/mapObjects/army/CStackInstance.h"
#include "../../lib/networkPacks/ArtifactLocation.h"
#include "../../lib/networkPacks/Component.h"
#include "../../lib/networkPacks/PacksForClient.h"
#include "../../lib/networkPacks/SaveLocalState.h"
#include "../../lib/networkPacks/TradeItem.h"
#include "../../lib/pathfinder/CGPathNode.h"
#include "../../lib/pathfinder/PathfinderCache.h"
#include "../../lib/pathfinder/PathfinderOptions.h"
#include "../../lib/spells/CSpellHandler.h"
#include "../../lib/texts/ITranslator.h"
#include "../../lib/texts/MetaString.h"

#include <charconv>

namespace bridge
{
namespace
{
/// A walk that needs more requests than this is stopped as blocked.
constexpr int MAX_MOVE_REQUESTS = 128;
/// Request results kept for the worker to read.
constexpr std::size_t MAX_REALIZED = 256;

RequestError badRequest(const std::string & message)
{
	return RequestError{"bad_request", message};
}

std::string translated(const std::string & textID)
{
	return GAME->translator().translate(textID);
}

std::string translated(const MetaString & text)
{
	return text.toString(&GAME->translator());
}

/// A position as messages write it: "(7,5,0)".
std::string where(const int3 & pos)
{
	return "(" + std::to_string(pos.x) + "," + std::to_string(pos.y) + "," + std::to_string(pos.z) + ")";
}

ObjectInstanceID objectID(const JsonNode & id, const std::string & field)
{
	if(!id.isNumber())
		throw badRequest(field + " must be an object id");
	return ObjectInstanceID(static_cast<int32_t>(id.Integer()));
}

SlotID slotID(const JsonNode & slot, const std::string & field)
{
	if(!slot.isNumber())
		throw badRequest(field + " must be a slot number");
	return SlotID(static_cast<int32_t>(slot.Integer()));
}

const std::string & keyParam(const JsonNode & key, const std::string & field)
{
	if(!key.isString())
		throw badRequest(field + " must be a key, such as \"core:skeleton\"");
	return key.String();
}

/// The entity of a handler with the key a request gives. Throws RequestError when there is none.
template<typename Handler>
auto byKey(const Handler & handler, const JsonNode & key, const std::string & field)
{
	const std::string & wanted = keyParam(key, field);
	for(const auto * each : handler.getObjects())
		if(each && each->getJsonKey() == wanted)
			return each;
	throw badRequest("no " + field + " with the key " + wanted);
}

GameResID resourceParam(const JsonNode & key, const std::string & field)
{
	if(key.isString())
		for(int index = GameResID::WOOD; index < GameResID::COUNT; ++index)
			if(GameResID::encode(index) == key.String())
				return GameResID(index);
	throw badRequest(field + " must be a resource key, such as \"wood\"");
}

/// The creatures a dwelling offers now, with their stock and price.
JsonNode offered(const CGDwelling & dwelling)
{
	JsonNode list;
	list.Vector();
	for(const auto & [available, creatures] : dwelling.creatures)
	{
		for(const CreatureID & each : creatures)
		{
			const CCreature * creature = each.toCreature();
			JsonNode entry;
			entry["creature"].String() = creature->getJsonKey();
			entry["name"].String() = creature->getNamePluralTranslated();
			entry["singular"].String() = creature->getNameSingularTranslated();
			entry["available"].Integer() = available;
			entry["cost"] = cost(creature->getFullRecruitCost());
			list.Vector().push_back(entry);
		}
	}
	return list;
}

std::string heroName(const CGHeroInstance & hero)
{
	return translated(hero.getNameTextID());
}

/// One side of an exchange or garrison question: the hero or object and its stacks by slot.
JsonNode side(const CArmedInstance & armed)
{
	JsonNode entry;
	entry["id"].Integer() = armed.id.getNum();
	if(const auto * hero = dynamic_cast<const CGHeroInstance *>(&armed))
		entry["name"].String() = heroName(*hero);
	else if(const auto * town = dynamic_cast<const CGTownInstance *>(&armed))
		entry["name"].String() = translated(town->getNameTextID());
	else
		entry["name"].String() = translated(armed.getObjectName());
	entry["army"] = army(armed);
	return entry;
}

/// A question with the values that change while it is open read again: a dwelling's stock, the armies of an exchange
/// or a garrison, a market's rates and goods.
JsonNode current(const CCallback & view, JsonNode question)
{
	const auto object = [&view](const JsonNode & id) -> const CGObjectInstance *
	{
		return id.isNumber() ? view.tryGetObj(ObjectInstanceID(static_cast<int32_t>(id.Integer()))) : nullptr;
	};
	const std::string & kind = question["kind"].String();
	if(kind == "recruitment")
	{
		if(const auto * dwelling = dynamic_cast<const CGDwelling *>(object(question["dwelling"])))
		{
			question["name"].String() = translated(dwelling->getObjectName());
			question["creatures"] = offered(*dwelling);
		}
	}
	else if(kind == "dialog")
	{
		// The visited object as the map shows it, such as the size of a group offering to join.
		if(const CGObjectInstance * visited = object(question["object"]))
			question["visited"] = mapObject(view, *visited);
	}
	else if(kind == "exchange" || kind == "garrison")
	{
		std::vector<const JsonNode *> ids;
		if(kind == "exchange")
			for(const JsonNode & id : question["heroes"].Vector())
				ids.push_back(&id);
		else
			ids = {&question["army"], &question["hero"]};
		JsonNode sides;
		sides.Vector();
		for(const JsonNode * id : ids)
			if(const auto * armed = dynamic_cast<const CArmedInstance *>(object(*id)))
				sides.Vector().push_back(side(*armed));
		question["sides"] = sides;
	}
	else if(kind == "market")
	{
		const auto * market = dynamic_cast<const IMarket *>(object(question["market"]));
		if(market && market->allowsTrade(EMarketMode::RESOURCE_RESOURCE))
			question["rates"] = marketRates(*market);
		if(market && market->allowsTrade(EMarketMode::RESOURCE_ARTIFACT))
			question["goods"] = artifactGoods(*market);
	}
	return question;
}

std::string componentType(ComponentType type)
{
	switch(type)
	{
		case ComponentType::PRIM_SKILL: return "primary_skill";
		case ComponentType::SEC_SKILL: return "secondary_skill";
		case ComponentType::RESOURCE: return "resource";
		case ComponentType::RESOURCE_PER_DAY: return "resource_per_day";
		case ComponentType::CREATURE: return "creature";
		case ComponentType::ARTIFACT: return "artifact";
		case ComponentType::SPELL_SCROLL: return "spell_scroll";
		case ComponentType::MANA: return "mana";
		case ComponentType::EXPERIENCE: return "experience";
		case ComponentType::LEVEL: return "level";
		case ComponentType::SPELL: return "spell";
		case ComponentType::MORALE: return "morale";
		case ComponentType::LUCK: return "luck";
		case ComponentType::BUILDING: return "building";
		case ComponentType::HERO_PORTRAIT: return "hero_portrait";
		case ComponentType::FLAG: return "flag";
		default: return "none";
	}
}

JsonNode component(const Component & each)
{
	JsonNode node;
	node["type"].String() = componentType(each.type);
	auto named = [&node](const std::string & key, const std::string & name)
	{
		node["key"].String() = key;
		node["name"].String() = name;
	};
	switch(each.type)
	{
		case ComponentType::PRIM_SKILL:
		{
			const std::string name = primarySkillName(each.subType.as<PrimarySkill>());
			named(name, name);
			break;
		}
		case ComponentType::SEC_SKILL:
			if(const auto * skill = each.subType.as<SecondarySkill>().toSkill())
				named(skill->getJsonKey(), skill->getNameTranslated());
			break;
		case ComponentType::RESOURCE:
		case ComponentType::RESOURCE_PER_DAY:
		{
			const std::string name = GameResID::encode(each.subType.as<GameResID>().getNum());
			named(name, name);
			break;
		}
		case ComponentType::CREATURE:
			if(const auto * creature = each.subType.as<CreatureID>().toCreature())
				named(creature->getJsonKey(), creature->getNamePluralTranslated());
			break;
		case ComponentType::ARTIFACT:
			if(const auto * artifact = each.subType.as<ArtifactID>().toArtifact())
				named(artifact->getJsonKey(), artifact->getNameTranslated());
			break;
		case ComponentType::SPELL_SCROLL:
		case ComponentType::SPELL:
			if(const auto * spell = each.subType.as<SpellID>().toSpell())
				named(spell->getJsonKey(), spell->getNameTranslated());
			break;
		case ComponentType::HERO_PORTRAIT:
			if(const auto * hero = each.subType.as<HeroTypeID>().toHeroType())
				named(hero->getJsonKey(), translated(hero->getNameTextID()));
			break;
		case ComponentType::FLAG:
		{
			const std::string name = colorName(each.subType.as<PlayerColor>());
			named(name, name);
			break;
		}
		case ComponentType::BUILDING:
		{
			const auto type = each.subType.as<BuildingTypeUniqueID>();
			const auto & buildings = type.getFaction().toFaction()->getTown()->buildings;
			const auto found = buildings.find(type.getBuilding());
			if(found != buildings.end())
				named(buildingKey(*found->second), found->second->getNameTranslated());
			break;
		}
		default:
			break;
	}
	if(each.value)
		node["value"].Integer() = *each.value;
	return node;
}

/// A hero's artifact place from a request: a slot name, or "backpack:N" with N up to backpackSize.
ArtifactPosition artifactPlace(const JsonNode & slot, const std::string & field, std::size_t backpackSize)
{
	if(!slot.isString())
		throw badRequest(field + " must be a slot name, such as \"feet\" or \"backpack:0\"");
	const std::string & name = slot.String();
	const std::string backpack = "backpack:";
	if(boost::algorithm::starts_with(name, backpack))
	{
		const std::string digits = name.substr(backpack.size());
		std::size_t index = 0;
		const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), index);
		if(digits.empty() || parsed.ec != std::errc() || parsed.ptr != digits.data() + digits.size() || index > backpackSize)
			throw badRequest(field + ": backpack:N needs N from 0 to " + std::to_string(backpackSize));
		return ArtifactPosition(ArtifactPosition::BACKPACK_START + static_cast<int>(index));
	}
	for(int each = 0; each < ArtifactPosition::BACKPACK_START; ++each)
		if(slotName(ArtifactPosition(each)) == name)
			return ArtifactPosition(each);
	throw badRequest(field + ": no slot " + name);
}

bool isQuestion(QuestionID questionID)
{
	return questionID != QuestionID::NONE && questionID.getNum() >= 0;
}
}

BridgePlayer::BridgePlayer(CClient & client)
	: client(client)
{
}

BridgePlayer::~BridgePlayer()
{
	stopWorker();
}

std::string BridgePlayer::getBattleAIName() const
{
	if(settings["ai"]["combatEnemyAI"].isString())
		return settings["ai"]["combatEnemyAI"].String();
	return "BattleAI";
}

void BridgePlayer::initGameInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CCallback> CB)
{
	env = ENV;
	cb = CB;
	cbc = CB;
	human = false;
	playerID = *CB->getPlayerID();
	liveState = client.gameStatePtr();
	act = std::make_shared<CCallback>(liveState, playerID, &client);
	act->waitTillRealize = true;
	worker = std::thread([this]()
	{
		work();
	});
	workerID = worker.get_id();
	logAi->info("The bridge player plays %s", playerID.toString());
}

void BridgePlayer::finish()
{
	stopWorker();
}

bool BridgePlayer::live() const
{
	return client.gameStatePtr() == liveState;
}

void BridgePlayer::submit(const std::string & method, const JsonNode & params, Reply reply)
{
	{
		std::scoped_lock lock(mx);
		if(!stopping)
		{
			jobs.push_back(Job{method, params, std::move(reply)});
			changed.notify_all();
			return;
		}
	}
	reply(JsonNode(), RequestError{"no_game", "the game is ending"});
}

JsonNode BridgePlayer::openQuestions(const CCallback & view) const
{
	std::scoped_lock lock(mx);
	JsonNode list;
	JsonVector & each = list.Vector();
	for(const auto & [id, question] : questions)
		each.push_back(current(view, question));
	return list;
}

void BridgePlayer::serverMessage(const std::string & text)
{
	std::scoped_lock lock(mx);
	if(collecting)
		messages.push_back(text);
}

void BridgePlayer::ask(QuestionID questionID, JsonNode question)
{
	if(!live() || !isQuestion(questionID))
		return;
	question = current(*cb, std::move(question));
	question["query"].Integer() = questionID.getNum();
	{
		std::scoped_lock lock(mx);
		questions[questionID] = question;
		changed.notify_all();
	}
	question["event"].String() = "query";
	question["color"].String() = playerID.toString();
	send(std::move(question), playerID);
}

void BridgePlayer::yourTurn(QuestionID questionID)
{
	// The turn-timer pause query, sent only to colours that are human on the server; any selection resumes the timer.
	if(live() && isQuestion(questionID))
		cb->selectionMade(0, questionID);
}

void BridgePlayer::heroGotLevel(const CGHeroInstance * hero, PrimarySkill pskill, const std::vector<SecondarySkill> & skills, bool moreLevelsFollow, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "level_up";
	question["hero"].Integer() = hero->id.getNum();
	question["name"].String() = heroName(*hero);
	question["level"].Integer() = hero->level;
	question["primary"].String() = primarySkillName(pskill);
	JsonVector & options = question["options"].Vector();
	for(const SecondarySkill & skill : skills)
	{
		JsonNode entry;
		entry["skill"].String() = skill.toSkill()->getJsonKey();
		entry["name"].String() = skill.toSkill()->getNameTranslated();
		entry["level"].Integer() = hero->getSecSkillLevel(skill) + 1;
		options.push_back(entry);
	}
	ask(questionID, std::move(question));
}

void BridgePlayer::commanderGotLevel(const CCommanderInstance * commander, std::vector<ui32> skills, bool moreLevelsFollow, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "commander_level";
	if(const CArmedInstance * armed = commander->getArmy())
		question["hero"].Integer() = armed->id.getNum();
	JsonVector & options = question["options"].Vector();
	for(ui32 skill : skills)
		options.push_back(JsonNode(static_cast<si64>(skill)));
	ask(questionID, std::move(question));
}

void BridgePlayer::showInfoDialog(EInfoWindowMode type, const std::string & text, const std::vector<Component> & components, int soundID)
{
	if(!live())
		return;
	JsonNode window;
	window["text"].String() = text;
	JsonVector & list = window["components"].Vector();
	for(const Component & each : components)
		list.push_back(component(each));
	std::scoped_lock lock(mx);
	if(collecting)
		shown.push_back(std::move(window));
}

void BridgePlayer::showBlockingDialog(const std::string & text, const std::vector<Component> & components, QuestionID questionID, const int soundID, bool selection, bool cancel, bool safeToAutoaccept)
{
	JsonNode question;
	question["kind"].String() = "dialog";
	question["text"].String() = text;
	JsonVector & list = question["components"].Vector();
	for(const Component & each : components)
		list.push_back(component(each));
	question["selection"].Bool() = selection;
	question["cancel"].Bool() = cancel;
	{
		std::scoped_lock lock(mx);
		if(!visits.empty() && visits.back().hasValue())
			question["object"].Integer() = visits.back().getNum();
	}
	ask(questionID, std::move(question));
}

void BridgePlayer::showGarrisonDialog(const CArmedInstance * up, const CGHeroInstance * down, QuestionID questionID, const MetaString & customTitle)
{
	JsonNode question;
	question["kind"].String() = "garrison";
	question["army"].Integer() = up->id.getNum();
	question["hero"].Integer() = down->id.getNum();
	ask(questionID, std::move(question));
}

void BridgePlayer::showTeleportDialog(const CGHeroInstance * hero, TeleportChannelID channel, TTeleportExitsList exits, bool impassable, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "teleport";
	question["hero"].Integer() = hero->id.getNum();
	JsonVector & list = question["exits"].Vector();
	for(const auto & [object, pos] : exits)
	{
		JsonNode entry;
		entry["object"].Integer() = object.getNum();
		entry["position"] = position(hero->convertToVisitablePos(pos));
		list.push_back(entry);
	}
	question["impassable"].Bool() = impassable;
	ask(questionID, std::move(question));
}

void BridgePlayer::showMapObjectSelectDialog(QuestionID questionID, const Component & icon, const MetaString & title, const MetaString & description, const std::vector<ObjectInstanceID> & objects)
{
	JsonNode question;
	question["kind"].String() = "object_select";
	question["title"].String() = translated(title);
	JsonVector & list = question["objects"].Vector();
	for(const ObjectInstanceID & id : objects)
	{
		if(const CGObjectInstance * object = cb->tryGetObj(id))
			list.push_back(mapObject(*cb, *object));
		else
		{
			JsonNode entry;
			entry["id"].Integer() = id.getNum();
			list.push_back(entry);
		}
	}
	ask(questionID, std::move(question));
}

void BridgePlayer::heroExchangeStarted(ObjectInstanceID hero1, ObjectInstanceID hero2, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "exchange";
	question["heroes"].Vector().push_back(JsonNode(static_cast<si64>(hero1.getNum())));
	question["heroes"].Vector().push_back(JsonNode(static_cast<si64>(hero2.getNum())));
	ask(questionID, std::move(question));
}

void BridgePlayer::showRecruitmentDialog(const CGDwelling * dwelling, const CArmedInstance * dst, int level, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "recruitment";
	question["dwelling"].Integer() = dwelling->id.getNum();
	question["army"].Integer() = dst->id.getNum();
	question["level"].Integer() = level;
	question["creatures"] = offered(*dwelling);
	ask(questionID, std::move(question));
}

void BridgePlayer::showMarketWindow(const IMarket * market, const CGHeroInstance * visitor, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "market";
	question["market"].Integer() = market->getObjInstanceID().getNum();
	if(visitor)
		question["hero"].Integer() = visitor->id.getNum();
	ask(questionID, std::move(question));
}

void BridgePlayer::showUniversityWindow(const IMarket * market, const CGHeroInstance * visitor, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "university";
	question["market"].Integer() = market->getObjInstanceID().getNum();
	if(visitor)
		question["hero"].Integer() = visitor->id.getNum();
	ask(questionID, std::move(question));
}

void BridgePlayer::showTavernWindow(const CGObjectInstance * object, const CGHeroInstance * visitor, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "tavern";
	question["object"].Integer() = object->id.getNum();
	if(visitor)
		question["hero"].Integer() = visitor->id.getNum();
	ask(questionID, std::move(question));
}

void BridgePlayer::showWorldViewEx(const std::vector<ObjectPosInfo> & objectPositions, bool showTerrain)
{
	if(!live())
		return;
	// The world view screen draws an icon per kind and flag (MapRendererWorldViewContext::selectOverlayImageForObject):
	// it shows which resource a mine or a pile holds, but not which artifact lies there or which hero stands there.
	JsonVector list;
	for(const ObjectPosInfo & each : objectPositions)
	{
		JsonNode entry;
		if(each.id == Obj::ARTIFACT)
			entry["type"].String() = "artifact";
		else if(each.id == Obj::HERO)
			entry["type"].String() = "hero";
		else if(each.id == Obj::TOWN)
			entry["type"].String() = "town";
		else if(each.id == Obj::MINE || each.id == Obj::RESOURCE)
		{
			entry["type"].String() = each.id == Obj::MINE ? "mine" : "resource";
			if(each.subId >= GameResID::WOOD && each.subId < GameResID::COUNT)
				entry["resource"].String() = GameResID::encode(each.subId);
		}
		else if(each.id == Obj::MONOLITH_ONE_WAY_ENTRANCE || each.id == Obj::MONOLITH_ONE_WAY_EXIT || each.id == Obj::MONOLITH_TWO_WAY)
			entry["type"].String() = "monolith";
		else if(each.id == Obj::SUBTERRANEAN_GATE)
			entry["type"].String() = "subterranean_gate";
		else
			continue;
		entry["position"] = position(each.pos);
		if(each.owner.isValidPlayer())
			entry["owner"].String() = each.owner.toString();
		list.push_back(entry);
	}
	std::scoped_lock lock(mx);
	if(collecting)
		viewed = std::move(list);
}

std::optional<BattleAction> BridgePlayer::makeSurrenderRetreatDecision(const BattleID & battleID, const BattleStateInfoForRetreat & battleState)
{
	return std::nullopt;
}

void BridgePlayer::heroVisit(const CGHeroInstance * visitor, const CGObjectInstance * visitedObj, bool start)
{
	if(!visitor || visitor->getOwner() != playerID)
		return;
	std::scoped_lock lock(mx);
	// Visits nest (a gate visits the hero on its other side) and end in stack order.
	if(start)
		visits.push_back(visitedObj ? visitedObj->id : ObjectInstanceID::NONE);
	else if(!visits.empty())
		visits.pop_back();
}

void BridgePlayer::playerBlocked(int reason, bool start)
{
	if(reason != PlayerBlocked::UPCOMING_BATTLE)
		return;
	std::scoped_lock lock(mx);
	if(start)
		battle = BattleState::UPCOMING;
	else if(battle == BattleState::UPCOMING)
		battle = BattleState::NONE;
	changed.notify_all();
}

void BridgePlayer::battleStart(const BattleID & battleID, const CCreatureSet * army1, const CCreatureSet * army2, int3 tile, const CGHeroInstance * hero1, const CGHeroInstance * hero2, BattleSide side, bool replayAllowed)
{
	{
		std::scoped_lock lock(mx);
		battle = BattleState::ONGOING;
		++battlesStarted;
		changed.notify_all();
	}
	CAdventureAI::battleStart(battleID, army1, army2, tile, hero1, hero2, side, replayAllowed);
}

void BridgePlayer::battleEnd(const BattleID & battleID, const BattleResult * br, QuestionID questionID)
{
	CAdventureAI::battleEnd(battleID, br, questionID);
	{
		std::scoped_lock lock(mx);
		battle = BattleState::ENDING;
		changed.notify_all();
	}
	// The battle replay query, sent only when a side is human on the server. Selection 0 keeps the result.
	if(live() && isQuestion(questionID))
		cb->selectionMade(0, questionID);
}

void BridgePlayer::battleEnded()
{
	std::scoped_lock lock(mx);
	battle = BattleState::NONE;
	changed.notify_all();
}

void BridgePlayer::requestSent(const CPackForServer * pack, int requestID)
{
	// The barrier is not the action being reported.
	if(std::this_thread::get_id() != workerID || dynamic_cast<const SaveLocalState *>(pack))
		return;
	std::scoped_lock lock(mx);
	lastSent = requestID;
	lastSentType = typeid(*pack).name();
}

void BridgePlayer::requestRealized(PackageApplied * pa)
{
	std::scoped_lock lock(mx);
	realized[pa->requestID] = pa->result;
	while(realized.size() > MAX_REALIZED)
		realized.erase(realized.begin());
	changed.notify_all();
}

void BridgePlayer::questionResolved(QuestionID questionID)
{
	std::scoped_lock lock(mx);
	questions.erase(questionID);
	changed.notify_all();
}

void BridgePlayer::stopWorker()
{
	{
		std::scoped_lock lock(mx);
		stopping = true;
		changed.notify_all();
	}
	if(worker.joinable() && std::this_thread::get_id() != workerID)
		worker.join();
}

void BridgePlayer::work()
{
	setThreadName("bridgePlayer");
	for(;;)
	{
		Job job;
		{
			std::unique_lock lock(mx);
			changed.wait(lock, [this]() { return stopping || !jobs.empty(); });
			if(stopping)
				break;
			job = std::move(jobs.front());
			jobs.pop_front();
		}
		try
		{
			std::shared_lock gameState(CGameState::mutex);
			const JsonNode result = run(job.method, job.params);
			job.reply(result, std::nullopt);
		}
		catch(const RequestError & error)
		{
			job.reply(JsonNode(), error);
		}
		catch(const TerminationRequestedException &)
		{
			job.reply(JsonNode(), RequestError{"no_game", "the game ended"});
			break;
		}
		catch(const std::exception & e)
		{
			logAi->error("Bridge player: %s failed: %s", job.method, e.what());
			job.reply(JsonNode(), RequestError{"internal_error", e.what()});
		}
	}

	std::deque<Job> left;
	{
		std::scoped_lock lock(mx);
		left.swap(jobs);
	}
	for(Job & job : left)
		job.reply(JsonNode(), RequestError{"no_game", "the game ended"});
}

JsonNode BridgePlayer::run(const std::string & method, const JsonNode & params)
{
	if(method == "answer")
		return answer(params);
	if(method == "cheat")
		return cheat(params);

	requireTurn();
	if(method == "move_hero")
		return moveHero(params);
	if(method == "end_turn")
		return endTurn();
	if(method == "build")
		return build(params);
	if(method == "recruit")
		return recruit(params);
	if(method == "recruit_hero")
		return recruitHero(params);
	if(method == "move_stack")
		return moveStack(params);
	if(method == "upgrade")
		return upgrade(params);
	if(method == "swap_garrison")
		return swapGarrison(params);
	if(method == "dismiss_hero")
		return dismissHero(params);
	if(method == "trade")
		return trade(params);
	if(method == "buy_artifact")
		return buyArtifact(params);
	if(method == "move_artifact")
		return moveArtifact(params);
	if(method == "cast_spell")
		return castSpell(params);
	throw RequestError{"unknown_method", "unknown method: " + method};
}

BridgePlayer::Action BridgePlayer::begin()
{
	std::scoped_lock lock(mx);
	lastSent = 0;
	lastSentType.clear();
	collecting = true;
	messages.clear();
	shown.clear();
	viewed.reset();
	return Action{battlesStarted};
}

void BridgePlayer::settle(Action & action)
{
	for(;;)
	{
		{
			auto unlockState = vstd::makeUnlockSharedGuard(CGameState::mutex);
			std::unique_lock lock(mx);
			changed.wait(lock, [this]() { return stopping || battle == BattleState::NONE || !questions.empty(); });
			if(stopping)
				throw TerminationRequestedException();
			if(battle != BattleState::NONE || battlesStarted == action.battlesBefore)
				return;
			action.battlesBefore = battlesStarted;
		}
		// Level-up queries follow BattleResult while the server processes the battle's last pack.
		// The server processes a player's requests in order, so they arrive before a later request is applied.
		barrier();
	}
}

void BridgePlayer::barrier()
{
	// The local state goes back unchanged: the server stores it and changes nothing else.
	const PlayerState * state = act->getPlayerState(playerID);
	act->saveLocalState(state && state->playerLocalSettings ? *state->playerLocalSettings : JsonNode());
}

std::optional<std::string> BridgePlayer::failure() const
{
	if(lastSent == 0)
		return "not_sent";
	const auto found = realized.find(lastSent);
	if(found == realized.end() || !found->second)
		return "blocked";
	// For a request it rejects, the server still sends PackageApplied with result true, plus a SystemMessage.
	const std::string rejection = "Got false in applying " + lastSentType;
	const bool refused = std::any_of(messages.begin(), messages.end(), [&rejection](const std::string & message)
	{
		return message.find(rejection) != std::string::npos;
	});
	if(refused)
		return "refused";
	return std::nullopt;
}

JsonNode BridgePlayer::outcome()
{
	std::scoped_lock lock(mx);
	collecting = false;
	JsonNode result;
	const auto reason = failure();
	result["done"].Bool() = !reason;
	if(reason)
		result["reason"].String() = *reason;
	result["resources"] = resourceAmounts(act->getResourceAmount());
	JsonVector & open = result["queries"].Vector();
	for(const auto & [id, question] : questions)
		open.push_back(current(*act, question));
	JsonVector & said = result["messages"].Vector();
	for(const std::string & message : messages)
		said.push_back(JsonNode(message));
	result["shown"].Vector() = std::move(shown);
	shown.clear();
	return result;
}

JsonNode BridgePlayer::perform(const std::function<void()> & request)
{
	Action action = begin();
	request();
	settle(action);
	return outcome();
}

void BridgePlayer::requireTurn() const
{
	if(!act->isPlayerMakingTurn(playerID))
		throw RequestError{"not_your_turn", "it is not " + playerID.toString() + "'s turn"};
}

const CGHeroInstance * BridgePlayer::ownHero(const JsonNode & id) const
{
	const ObjectInstanceID heroID = objectID(id, "hero");
	const CGHeroInstance * hero = act->getHero(heroID);
	if(!hero || hero->getOwner() != playerID)
		throw RequestError{"bad_hero", "no hero " + std::to_string(heroID.getNum()) + " of this player"};
	return hero;
}

const CGTownInstance * BridgePlayer::seenTown(const JsonNode & id) const
{
	const ObjectInstanceID townID = objectID(id, "town");
	const CGTownInstance * town = act->getTown(townID);
	if(!town)
		throw RequestError{"bad_object", "no town " + std::to_string(townID.getNum()) + " the player sees"};
	return town;
}

const CArmedInstance * BridgePlayer::seenArmy(const JsonNode & id) const
{
	const ObjectInstanceID armyID = objectID(id, "army");
	const auto * armed = dynamic_cast<const CArmedInstance *>(act->tryGetObj(armyID));
	if(!armed)
		throw RequestError{"bad_object", "no army " + std::to_string(armyID.getNum()) + " the player sees"};
	return armed;
}

JsonNode BridgePlayer::answer(const JsonNode & params)
{
	if(!params["query"].isNumber())
		throw badRequest("answer needs params.query, a query id");
	const QuestionID questionID(static_cast<int32_t>(params["query"].Integer()));
	JsonNode question;
	{
		std::scoped_lock lock(mx);
		auto found = questions.find(questionID);
		if(found == questions.end())
			throw RequestError{"bad_query", "no open query " + std::to_string(questionID.getNum())};
		question = found->second;
	}

	const JsonNode & choice = params["choice"];
	const std::string & kind = question["kind"].String();
	std::optional<int32_t> reply;
	if(kind == "object_select")
	{
		if(!choice.isNull())
		{
			if(!choice.isNumber())
				throw badRequest("choice is an object id from objects, or null to cancel");
			const auto & objects = question["objects"].Vector();
			const bool listed = std::any_of(objects.begin(), objects.end(), [&choice](const JsonNode & object)
			{
				return object["id"].Integer() == choice.Integer();
			});
			if(!listed)
				throw badRequest("choice must be the id of one of the objects offered");
			reply = static_cast<int32_t>(choice.Integer());
		}
	}
	else
	{
		if(!choice.isNumber())
			throw badRequest("choice must be a number");
		const auto value = choice.Integer();
		auto inRange = [&value](si64 low, si64 high, const std::string & what)
		{
			if(value < low || value > high)
				throw badRequest("choice must be from " + std::to_string(low) + " to " + std::to_string(high) + ": " + what);
		};
		if(kind == "level_up" || kind == "commander_level")
			inRange(0, std::max<si64>(0, static_cast<si64>(question["options"].Vector().size()) - 1), "an index into options");
		else if(kind == "teleport")
			inRange(-1, static_cast<si64>(question["exits"].Vector().size()) - 1, "an index into exits, or -1 for a random one");
		else if(kind == "dialog" && question["selection"].Bool())
			inRange(question["cancel"].Bool() ? 0 : 1, static_cast<si64>(question["components"].Vector().size()), "a component from 1, or 0 to decline");
		else if(kind == "dialog")
			inRange(0, 1, "1 is yes, 0 is no");
		else
			inRange(0, 0, "0 closes it");
		reply = static_cast<int32_t>(value);
	}

	return perform([&]()
	{
		act->sendQuestionAnswer(reply, questionID);
		std::scoped_lock lock(mx);
		// Queries without a QuestionResolved pack close with the answer. Erased before settle(): an open query ends
		// its wait, so a battle the answer starts would not be waited for.
		if(!failure())
			questions.erase(questionID);
	});
}

JsonNode BridgePlayer::moveHero(const JsonNode & params)
{
	const ObjectInstanceID heroID = ownHero(params["hero"])->id;
	const int3 to = parsePosition(params["to"], "to");
	if(!act->isInTheMap(to))
		throw badRequest("to is outside the map");

	Action action = begin();
	std::string stopped;
	int requests = 0;
	bool moved = false;
	for(;;)
	{
		const CGHeroInstance * hero = act->getHero(heroID);
		if(!hero || hero->getOwner() != playerID)
		{
			stopped = "hero_gone";
			break;
		}
		if(hero->visitablePos() == to)
		{
			stopped = "arrived";
			break;
		}
		{
			std::scoped_lock lock(mx);
			if(!questions.empty())
			{
				stopped = "query";
				break;
			}
		}
		if(requests == MAX_MOVE_REQUESTS)
		{
			stopped = "blocked";
			break;
		}

		// The same pathfinder the player's clicks use: fog of war, guards, roads and boats count.
		PathfinderCache pathfinder(act.get(), PathfinderOptions(*act));
		const std::shared_ptr<const CPathsInfo> paths = pathfinder.getPathsInfo(hero);
		CGPath path;
		if(!paths->getPath(path, to) || !path.hasNextNode())
		{
			if(requests == 0)
			{
				std::scoped_lock lock(mx);
				collecting = false;
				throw RequestError{"no_route", "hero " + std::to_string(heroID.getNum()) + " has no route to " + where(to)};
			}
			stopped = "blocked";
			break;
		}
		const CGPathNode & next = path.nextNode();
		if(next.turns > 0)
		{
			stopped = "no_movement";
			break;
		}

		const int3 before = hero->visitablePos();
		const int movementBefore = hero->movementPointsRemaining();
		bool aimedAtTarget = false;
		if(next.isTeleportAction())
			act->moveHero(hero, hero->anchorPos(), false);
		else
		{
			// Batched as HeroMovementController does: one request per stretch that ends before a teleport, a new
			// turn, a change of layer, a guard's zone or a visitable object.
			const EPathfindingLayer layer = next.layer;
			const bool transit = layer == EPathfindingLayer::AIR || layer == EPathfindingLayer::WATER;
			std::vector<int3> stretch;
			for(const CGPathNode & node : std::views::reverse(path.nodes))
			{
				if(node.coord == before)
					continue;
				if(node.isTeleportAction() || node.turns != 0 || node.layer != layer)
					break;
				stretch.push_back(hero->convertFromVisitablePos(node.coord));
				aimedAtTarget = node.coord == to;
				if(act->guardingCreaturePosition(node.coord) != int3(-1, -1, -1))
					break;
				if(!act->getVisitableObjs(node.coord).empty())
					break;
			}
			act->moveHero(hero, stretch, transit, layer);
		}
		++requests;
		settle(action);

		hero = act->getHero(heroID);
		const bool steppedNow = hero && (hero->visitablePos() != before || hero->movementPointsRemaining() != movementBefore);
		if(steppedNow)
			moved = true;
		// The target is visited from beside it, or fought from there, so the walk ends at it.
		if(steppedNow && aimedAtTarget)
		{
			stopped = "arrived";
			break;
		}
		if(hero && !steppedNow)
		{
			std::scoped_lock lock(mx);
			if(questions.empty())
			{
				stopped = "blocked";
				break;
			}
		}
	}

	// A hero that is gone after a request lost a battle or left the map: the walk happened.
	const bool done = moved || stopped == "arrived" || (stopped == "hero_gone" && requests > 0);
	{
		// A question the visit at the end opened (a dwelling, a hero to trade with) comes next.
		std::scoped_lock lock(mx);
		if(stopped == "arrived" && !questions.empty())
			stopped = "query";
	}
	JsonNode result = outcome();
	result["done"].Bool() = done;
	if(done)
		result.Struct().erase("reason");
	else if(stopped == "query")
		result["reason"].String() = "blocked";
	else if(!result.Struct().count("reason"))
		result["reason"].String() = "refused";
	result["hero"].Integer() = heroID.getNum();
	if(const CGHeroInstance * hero = act->getHero(heroID))
	{
		result["position"] = position(hero->visitablePos());
		result["movement"].Integer() = hero->movementPointsRemaining();
	}
	result["stopped"].String() = stopped;
	return result;
}

JsonNode BridgePlayer::endTurn()
{
	return perform([this]()
	{
		act->endTurn();
	});
}

JsonNode BridgePlayer::build(const JsonNode & params)
{
	const CGTownInstance * town = seenTown(params["town"]);
	const std::string key = keyParam(params["building"], "building");
	std::optional<BuildingID> building;
	for(const auto & [id, each] : town->getTown()->buildings)
		if(buildingKey(*each) == key)
			building = id;
	if(!building)
		throw badRequest("no building " + key + " in this town's faction");
	return perform([&]()
	{
		act->buildBuilding(town, *building);
	});
}

JsonNode BridgePlayer::recruit(const JsonNode & params)
{
	const ObjectInstanceID fromID = objectID(params["from"], "from");
	const auto * dwelling = dynamic_cast<const CGDwelling *>(act->tryGetObj(fromID));
	if(!dwelling)
		throw RequestError{"bad_object", "object " + std::to_string(fromID.getNum()) + " is not a town or dwelling the player sees"};
	const CCreature * creature = byKey(*LIBRARY->creh, params["creature"], "creature");
	if(!params["count"].isNumber() || params["count"].Integer() < 1)
		throw badRequest("count must be at least 1");
	const auto count = static_cast<ui32>(params["count"].Integer());
	const CArmedInstance * destination = seenArmy(params["to"]);
	return perform([&]()
	{
		act->recruitCreatures(dwelling, destination, creature->getId(), count);
	});
}

JsonNode BridgePlayer::recruitHero(const JsonNode & params)
{
	const ObjectInstanceID placeID = objectID(params["town"], "town");
	const ObjectInstanceID heroID = objectID(params["hero"], "hero");
	// A town of the player's, or a tavern on the map while its question is open (a hero visits it).
	const CGObjectInstance * place = nullptr;
	const CGTownInstance * town = act->getTown(placeID);
	if(town && town->getOwner() == playerID)
		place = town;
	else
	{
		std::scoped_lock lock(mx);
		for(const auto & [questionID, question] : questions)
			if(question["kind"].String() == "tavern" && question["object"].Integer() == placeID.getNum())
				place = act->tryGetObj(placeID);
	}
	if(!place)
		throw RequestError{"bad_object", "object " + std::to_string(placeID.getNum()) + " is neither a town of this player nor a tavern with an open tavern query"};
	const CGHeroInstance * hero = nullptr;
	for(const CGHeroInstance * each : act->getAvailableHeroes(place))
		if(each->id == heroID)
			hero = each;
	if(!hero)
		throw RequestError{"bad_hero", "hero " + std::to_string(heroID.getNum()) + " is not for hire there"};
	return perform([&]()
	{
		act->recruitHero(place, hero);
	});
}

JsonNode BridgePlayer::moveStack(const JsonNode & params)
{
	const JsonNode & from = params["from"];
	const JsonNode & to = params["to"];
	if(!from.isStruct() || !to.isStruct())
		throw badRequest("from and to must be {\"army\", \"slot\"}");
	const CArmedInstance * source = seenArmy(from["army"]);
	const SlotID sourceSlot = slotID(from["slot"], "from.slot");
	const CArmedInstance * destination = seenArmy(to["army"]);
	const SlotID targetSlot = slotID(to["slot"], "to.slot");
	const CStackInstance * stack = source->getStackPtr(sourceSlot);
	const int whole = stack ? stack->getCount() : 0;
	std::optional<int> count;
	if(!params["count"].isNull())
	{
		if(!params["count"].isNumber() || params["count"].Integer() < 1)
			throw badRequest("count must be at least 1");
		count = static_cast<int>(params["count"].Integer());
	}
	const CStackInstance * there = destination->getStackPtr(targetSlot);
	const int holds = there ? there->getCount() : 0;
	return perform([&]()
	{
		if(!count || *count == whole)
			act->mergeOrSwapStacks(source, destination, sourceSlot, targetSlot);
		else
			act->splitStack(source, destination, sourceSlot, targetSlot, *count + holds);
	});
}

JsonNode BridgePlayer::upgrade(const JsonNode & params)
{
	const CArmedInstance * armed = seenArmy(params["army"]);
	const SlotID slot = slotID(params["slot"], "slot");
	const CCreature * target = byKey(*LIBRARY->creh, params["to"], "to");
	return perform([&]()
	{
		act->upgradeCreature(armed, slot, target->getId());
	});
}

JsonNode BridgePlayer::swapGarrison(const JsonNode & params)
{
	const CGTownInstance * town = seenTown(params["town"]);
	return perform([&]()
	{
		act->swapGarrisonHero(town);
	});
}

JsonNode BridgePlayer::dismissHero(const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(params["hero"]);
	return perform([&]()
	{
		act->dismissHero(hero);
	});
}

JsonNode BridgePlayer::trade(const JsonNode & params)
{
	const ObjectInstanceID marketID = objectID(params["market"], "market");
	if(!dynamic_cast<const IMarket *>(act->tryGetObj(marketID)))
		throw RequestError{"bad_object", "object " + std::to_string(marketID.getNum()) + " is not a market the player sees"};
	const GameResID give = resourceParam(params["give"], "give");
	const GameResID take = resourceParam(params["take"], "take");
	if(!params["amount"].isNumber() || params["amount"].Integer() < 1)
		throw badRequest("amount must be at least 1");
	const auto amount = static_cast<ui32>(params["amount"].Integer());
	const CGHeroInstance * hero = params["hero"].isNull() ? nullptr : ownHero(params["hero"]);
	return perform([&]()
	{
		act->trade(marketID, EMarketMode::RESOURCE_RESOURCE, TradeItemSell(give), TradeItemBuy(take), amount, hero);
	});
}

JsonNode BridgePlayer::buyArtifact(const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(params["hero"]);
	const CArtifact * artifact = byKey(*LIBRARY->arth, params["artifact"], "artifact");
	if(params["market"].isNull())
	{
		// The town's offer to a hero in it: the mage guild's spell book or a war machine from the blacksmith.
		return perform([&]()
		{
			act->buyArtifact(hero, artifact->getId());
		});
	}
	const ObjectInstanceID marketID = objectID(params["market"], "market");
	if(!dynamic_cast<const IMarket *>(act->tryGetObj(marketID)))
		throw RequestError{"bad_object", "object " + std::to_string(marketID.getNum()) + " is not a market the player sees"};
	// What the market window sends: gold for one artifact.
	return perform([&]()
	{
		act->trade(marketID, EMarketMode::RESOURCE_ARTIFACT, TradeItemSell(GameResID(GameResID::GOLD)), TradeItemBuy(artifact->getId()), 1, hero);
	});
}

JsonNode BridgePlayer::moveArtifact(const JsonNode & params)
{
	const JsonNode & from = params["from"];
	const JsonNode & to = params["to"];
	if(!from.isStruct() || !to.isStruct())
		throw badRequest("from and to must be {\"hero\", \"slot\"}");
	const CGHeroInstance * giver = ownHero(from["hero"]);
	const CGHeroInstance * receiver = ownHero(to["hero"]);
	const ArtifactPosition fromSlot = artifactPlace(from["slot"], "from.slot", giver->artifactsInBackpack.size());
	const ArtifactPosition toSlot = artifactPlace(to["slot"], "to.slot", receiver->artifactsInBackpack.size());
	return perform([&]()
	{
		act->swapArtifacts(ArtifactLocation(giver->id, fromSlot), ArtifactLocation(receiver->id, toSlot));
	});
}

JsonNode BridgePlayer::castSpell(const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(params["hero"]);
	const CSpell * spell = byKey(*LIBRARY->spellh, params["spell"], "spell");
	int3 at(-1, -1, -1);
	if(!params["at"].isNull())
	{
		at = parsePosition(params["at"], "at");
		if(!act->isInTheMap(at))
			throw badRequest("at is outside the map");
	}
	JsonNode result = perform([&]()
	{
		act->castSpell(hero, spell->getId(), at);
	});
	// View Air and View Earth: what the world view screen showed.
	std::scoped_lock lock(mx);
	if(viewed)
		result["seen"].Vector() = std::move(*viewed);
	viewed.reset();
	return result;
}

JsonNode BridgePlayer::cheat(const JsonNode & params)
{
	// Sends the text as chat (PlayerMessage), which the server reads as a cheat code. Probes only.
	if(!cheatsAllowed())
		throw RequestError{"not_allowed", "cheats are off (vcmiclient --bridge-cheats)"};
	if(!params["text"].isString() || params["text"].String().empty())
		throw badRequest("cheat needs params.text, a VCMI cheat code such as \"vcmiteleport 52 61 0\"");
	const CGObjectInstance * object = nullptr;
	if(!params["object"].isNull())
	{
		const ObjectInstanceID objectId = objectID(params["object"], "object");
		object = act->tryGetObj(objectId);
		if(!object)
			throw RequestError{"bad_object", "no object " + std::to_string(objectId.getNum()) + " the player sees"};
	}
	JsonNode result = perform([&]()
	{
		act->sendMessage(params["text"].String(), object);
	});
	// The cheat's effects are applied before the server answers a request sent after it.
	barrier();
	return result;
}
}
