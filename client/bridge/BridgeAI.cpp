/*
 * BridgeAI.cpp, part of the onemoreturn bridge for VCMI
 *
 * Threads: game callbacks arrive on the network thread. They record what
 * they report, post an event and return; answers they must give at once go
 * out without waiting. Actions run on one worker thread per bridge AI, under
 * the shared game-state lock, and wait for the server with that lock
 * released, as Nullkiller does.
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "BridgeAI.h"

#include "Bridge.h"
#include "BridgeSnapshot.h"

#include "../Client.h"
#include "../GameInstance.h"

#include "../../lib/CConfigHandler.h"
#include "../../lib/CCreatureHandler.h"
#include "../../lib/CPlayerState.h"
#include "../../lib/IGameSettings.h"
#include "../../lib/CSkillHandler.h"
#include "../../lib/CThreadHelper.h"
#include "../../lib/ConditionalWait.h"
#include "../../lib/UnlockGuard.h"
#include "../../lib/battle/BattleAction.h"
#include "../../lib/callback/CCallback.h"
#include "../../lib/entities/artifact/ArtifactUtils.h"
#include "../../lib/entities/artifact/CArtHandler.h"
#include "../../lib/entities/artifact/CArtifact.h"
#include "../../lib/entities/artifact/CArtifactInstance.h"
#include "../../lib/entities/building/CBuilding.h"
#include "../../lib/entities/faction/CTown.h"
#include "../../lib/entities/hero/CHero.h"
#include "../../lib/gameState/CGameState.h"
#include "../../lib/gameState/UpgradeInfo.h"
#include "../../lib/mapObjects/CGDwelling.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/mapObjects/CGTownInstance.h"
#include "../../lib/mapObjects/IMarket.h"
#include "../../lib/mapObjects/army/CCommanderInstance.h"
#include "../../lib/mapObjects/army/CStackInstance.h"
#include "../../lib/mapping/TerrainTile.h"
#include "../../lib/networkPacks/Component.h"
#include "../../lib/networkPacks/PacksForClient.h"
#include "../../lib/networkPacks/SaveLocalState.h"
#include "../../lib/networkPacks/TradeItem.h"
#include "../../lib/pathfinder/CGPathNode.h"
#include "../../lib/pathfinder/PathfinderCache.h"
#include "../../lib/pathfinder/PathfinderOptions.h"
#include "../../lib/networkPacks/ArtifactLocation.h"
#include "../../lib/spells/CSpellHandler.h"
#include "../../lib/spells/Problem.h"
#include "../../lib/spells/adventure/AdventureSpellEffect.h"
#include "../../lib/spells/adventure/DimensionDoorEffect.h"
#include "../../lib/spells/adventure/SummonBoatEffect.h"
#include "../../lib/spells/adventure/TownPortalEffect.h"
#include "../../lib/texts/ITranslator.h"
#include "../../lib/texts/MetaString.h"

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

RequestError notAllowed(const std::string & message)
{
	return RequestError{"not_allowed", message};
}

std::string translated(const std::string & textID)
{
	return GAME->translator().translate(textID);
}

std::string translated(const MetaString & text)
{
	return text.toString(&GAME->translator());
}

/// A name as requests may write it: lower case, without spaces.
std::string normalised(const std::string & text)
{
	std::string out;
	for(const char c : text)
		if(!std::isspace(static_cast<unsigned char>(c)))
			out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

/// A key without its mod scope: "wyvernMonarch" for "core:wyvernMonarch".
std::string unscoped(const std::string & key)
{
	const auto colon = key.rfind(':');
	return colon == std::string::npos ? key : key.substr(colon + 1);
}

/// The candidate that `wanted` names. Every candidate's first name is tried, then every candidate's second, and so
/// on (key, key without scope, then names), ignoring case and spaces.
template<typename Item>
std::optional<Item> byName(const std::string & wanted, const std::vector<Item> & candidates, const std::function<std::vector<std::string>(const Item &)> & names)
{
	const std::string target = normalised(wanted);
	std::vector<std::vector<std::string>> all;
	std::size_t ranks = 0;
	for(const Item & each : candidates)
	{
		all.push_back(names(each));
		ranks = std::max(ranks, all.back().size());
	}
	for(std::size_t rank = 0; rank < ranks; ++rank)
		for(std::size_t each = 0; each < candidates.size(); ++each)
			if(rank < all[each].size() && normalised(all[each][rank]) == target)
				return candidates[each];
	return std::nullopt;
}

ObjectInstanceID objectID(const JsonNode & id, const std::string & field)
{
	if(!id.isNumber())
		throw badRequest(field + " must be an object id");
	return ObjectInstanceID(static_cast<int32_t>(id.Integer()));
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

/// One side of an exchange or garrison question: the hero or object and its stacks by slot.
JsonNode side(const CArmedInstance & armed)
{
	JsonNode entry;
	entry["id"].Integer() = armed.id.getNum();
	if(const auto * hero = dynamic_cast<const CGHeroInstance *>(&armed))
		entry["name"].String() = translated(hero->getNameTextID());
	else if(const auto * town = dynamic_cast<const CGTownInstance *>(&armed))
		entry["name"].String() = translated(town->getNameTextID());
	else
		entry["name"].String() = translated(armed.getObjectName());
	entry["army"] = army(armed);
	return entry;
}

/// A question with the values that change while it is open read again: a dwelling's stock,
/// the armies of an exchange or a garrison, a market's rates.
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
		// The Black Market's window: what it sells and at what price.
		if(market && market->allowsTrade(EMarketMode::RESOURCE_ARTIFACT))
			question["goods"] = artifactGoods(*market);
	}
	return question;
}

int3 parsePosition(const JsonNode & node, const std::string & field)
{
	if(!node["x"].isNumber() || !node["y"].isNumber() || !node["z"].isNumber())
		throw badRequest(field + " must be a position {\"x\", \"y\", \"z\"}");
	return int3(static_cast<int>(node["x"].Integer()), static_cast<int>(node["y"].Integer()), static_cast<int>(node["z"].Integer()));
}

std::optional<GameResID> parseResource(const std::string & name)
{
	for(int index = GameResID::WOOD; index < GameResID::COUNT; ++index)
		if(GameResID::encode(index) == name)
			return GameResID(index);
	return std::nullopt;
}

std::string buildingProblem(EBuildingState state)
{
	switch(state)
	{
		case EBuildingState::HAVE_CAPITAL: return "the player has a capitol already";
		case EBuildingState::NO_WATER: return "the town is not by the sea";
		case EBuildingState::FORBIDDEN: return "the map forbids it";
		case EBuildingState::ADD_MAGES_GUILD: return "the mage guild must be built first";
		case EBuildingState::ALREADY_PRESENT: return "it is built already";
		case EBuildingState::CANT_BUILD_TODAY: return "the town has built today already";
		case EBuildingState::NO_RESOURCES: return "the player cannot afford it";
		case EBuildingState::PREREQUIRES: return "the buildings it needs are not built";
		case EBuildingState::MISSING_BASE: return "the building it upgrades is not built";
		case EBuildingState::TOWN_NOT_OWNED: return "the town is not the player's";
		default: return "the game does not allow it";
	}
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
		default:
			break;
	}
	if(each.value)
		node["value"].Integer() = *each.value;
	return node;
}

std::string heroName(const CGHeroInstance & hero)
{
	return translated(hero.getNameTextID());
}

/// A number as the game's windows write gold: "2,500".
std::string thousands(si64 value)
{
	std::string digits = std::to_string(value < 0 ? -value : value);
	for(auto at = static_cast<std::ptrdiff_t>(digits.size()) - 3; at > 0; at -= 3)
		digits.insert(static_cast<std::size_t>(at), ",");
	return (value < 0 ? "-" : "") + digits;
}

/// A town's, a hero's or another object's name, as its window titles it.
std::string objectName(const CGObjectInstance & object)
{
	if(const auto * town = dynamic_cast<const CGTownInstance *>(&object))
		return translated(town->getNameTextID());
	if(const auto * hero = dynamic_cast<const CGHeroInstance *>(&object))
		return heroName(*hero);
	return translated(object.getObjectName());
}

/// The artifact type a request names: its key, its key without scope, or its name; "spellbook" for the spell book.
const CArtifact * artifactNamed(const std::string & wanted)
{
	if(normalised(wanted) == "spellbook")
		return ArtifactID(ArtifactID::SPELLBOOK).toArtifact();
	std::vector<const CArtifact *> all;
	for(const CArtifact * each : LIBRARY->arth->getObjects())
		if(each)
			all.push_back(each);
	const auto found = byName<const CArtifact *>(wanted, all, [](const CArtifact * const & each)
	{
		return std::vector<std::string>{each->getJsonKey(), unscoped(each->getJsonKey()), each->getNameTranslated()};
	});
	return found.value_or(nullptr);
}

/// The spell a request names: its key, its key without scope, or its name.
const CSpell * spellNamed(const std::string & wanted)
{
	std::vector<const CSpell *> all;
	for(const CSpell * each : LIBRARY->spellh->getObjects())
		if(each && !each->isCreatureAbility())
			all.push_back(each);
	const auto found = byName<const CSpell *>(wanted, all, [](const CSpell * const & each)
	{
		return std::vector<std::string>{each->getJsonKey(), unscoped(each->getJsonKey()), each->getNameTranslated()};
	});
	return found.value_or(nullptr);
}

/// What the game's spell checks said, or the fallback when they said nothing.
std::string problemText(const spells::detail::ProblemImpl & problem, const std::string & fallback)
{
	std::vector<std::string> texts;
	problem.getAll(texts);
	return texts.empty() ? fallback : boost::algorithm::join(texts, " ");
}

/// A skill level's name: none, basic, advanced, expert.
std::string masteryName(int level)
{
	static const std::array<std::string, 4> names = {"none", "basic", "advanced", "expert"};
	return names.at(std::clamp(level, 0, 3));
}

/// A hero's artifacts for an error text: "worn: feet Boots of Speed, ...; backpack: 0 Ring of Vitality, ...".
std::string artifactsText(const CGHeroInstance & hero)
{
	std::vector<std::string> worn;
	for(const auto & [slot, info] : hero.artifactsWorn)
		if(info.getArt() && !info.locked && !vstd::contains(ArtifactUtils::unmovableSlots(), slot))
			worn.push_back(slotName(slot) + " " + info.getArt()->getType()->getNameTranslated());
	std::vector<std::string> backpack;
	for(std::size_t index = 0; index < hero.artifactsInBackpack.size(); ++index)
		if(const CArtifactInstance * instance = hero.artifactsInBackpack[index].getArt())
			backpack.push_back(std::to_string(index) + " " + instance->getType()->getNameTranslated());
	return "worn: " + (worn.empty() ? std::string("nothing") : boost::algorithm::join(worn, ", "))
		+ "; backpack: " + (backpack.empty() ? std::string("empty") : boost::algorithm::join(backpack, ", "));
}

/// Where a hero carries an artifact instance now: its worn slot or its backpack place.
std::optional<ArtifactPosition> artifactSlot(const CGHeroInstance & hero, const ArtifactInstanceID & id)
{
	for(const auto & [slot, info] : hero.artifactsWorn)
		if(info.getArt() && !info.locked && info.getArt()->getId() == id)
			return slot;
	for(std::size_t index = 0; index < hero.artifactsInBackpack.size(); ++index)
		if(const CArtifactInstance * instance = hero.artifactsInBackpack[index].getArt(); instance && instance->getId() == id)
			return ArtifactPosition(ArtifactPosition::BACKPACK_START + static_cast<int>(index));
	return std::nullopt;
}

/// The artifact instances a hero carries, worn or in the backpack.
std::set<ArtifactInstanceID> artifactIds(const CGHeroInstance & hero)
{
	std::set<ArtifactInstanceID> ids;
	for(const auto & [slot, info] : hero.artifactsWorn)
		if(info.getArt() && !info.locked)
			ids.insert(info.getArt()->getId());
	for(const auto & info : hero.artifactsInBackpack)
		if(info.getArt())
			ids.insert(info.getArt()->getId());
	return ids;
}

/// A spell as results list it: key and name.
JsonNode spellJson(const SpellID & id)
{
	JsonNode entry;
	entry["spell"].String() = id.toSpell()->getJsonKey();
	entry["name"].String() = id.toSpell()->getNameTranslated();
	return entry;
}

bool isQuestion(QuestionID questionID)
{
	return questionID != QuestionID::NONE && questionID.getNum() >= 0;
}
}

BridgeAI::BridgeAI(CClient & client)
	: client(client)
{
}

BridgeAI::~BridgeAI()
{
	stopWorker();
}

std::string BridgeAI::getBattleAIName() const
{
	if(settings["ai"]["combatEnemyAI"].isString())
		return settings["ai"]["combatEnemyAI"].String();
	return "BattleAI";
}

void BridgeAI::initGameInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CCallback> CB)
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
	logAi->info("Bridge AI plays %s", playerID.toString());
}

void BridgeAI::finish()
{
	stopWorker();
}

bool BridgeAI::live() const
{
	return client.gameStatePtr() == liveState;
}

void BridgeAI::submit(const std::string & method, const JsonNode & params, Reply reply)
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

JsonNode BridgeAI::openQuestions(const CCallback & view) const
{
	std::scoped_lock lock(mx);
	JsonNode list;
	JsonVector & each = list.Vector();
	for(const auto & [id, question] : questions)
		each.push_back(current(view, question));
	return list;
}

void BridgeAI::serverMessage(const std::string & text)
{
	std::scoped_lock lock(mx);
	if(collecting)
		messages.push_back(text);
}

void BridgeAI::ask(QuestionID questionID, JsonNode question)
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

void BridgeAI::yourTurn(QuestionID questionID)
{
	// The turn-timer pause query, sent only to colours that are human on the server; any selection resumes the timer.
	if(live() && isQuestion(questionID))
		cb->selectionMade(0, questionID);
}

void BridgeAI::heroGotLevel(const CGHeroInstance * hero, PrimarySkill pskill, const std::vector<SecondarySkill> & skills, bool moreLevelsFollow, QuestionID questionID)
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

void BridgeAI::commanderGotLevel(const CCommanderInstance * commander, std::vector<ui32> skills, bool moreLevelsFollow, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "commander_level";
	if(const CArmedInstance * army = commander->getArmy())
		question["hero"].Integer() = army->id.getNum();
	JsonVector & options = question["options"].Vector();
	for(ui32 skill : skills)
		options.push_back(JsonNode(static_cast<si64>(skill)));
	ask(questionID, std::move(question));
}

void BridgeAI::showInfoDialog(EInfoWindowMode type, const std::string & text, const std::vector<Component> & components, int soundID)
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

void BridgeAI::showBlockingDialog(const std::string & text, const std::vector<Component> & components, QuestionID questionID, const int soundID, bool selection, bool cancel, bool safeToAutoaccept)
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

void BridgeAI::showGarrisonDialog(const CArmedInstance * up, const CGHeroInstance * down, QuestionID questionID, const MetaString & customTitle)
{
	JsonNode question;
	question["kind"].String() = "garrison";
	question["army"].Integer() = up->id.getNum();
	question["hero"].Integer() = down->id.getNum();
	ask(questionID, std::move(question));
}

void BridgeAI::showTeleportDialog(const CGHeroInstance * hero, TeleportChannelID channel, TTeleportExitsList exits, bool impassable, QuestionID questionID)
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

void BridgeAI::showMapObjectSelectDialog(QuestionID questionID, const Component & icon, const MetaString & title, const MetaString & description, const std::vector<ObjectInstanceID> & objects)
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

void BridgeAI::heroExchangeStarted(ObjectInstanceID hero1, ObjectInstanceID hero2, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "exchange";
	question["heroes"].Vector().push_back(JsonNode(static_cast<si64>(hero1.getNum())));
	question["heroes"].Vector().push_back(JsonNode(static_cast<si64>(hero2.getNum())));
	ask(questionID, std::move(question));
}

void BridgeAI::showRecruitmentDialog(const CGDwelling * dwelling, const CArmedInstance * dst, int level, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "recruitment";
	question["dwelling"].Integer() = dwelling->id.getNum();
	question["army"].Integer() = dst->id.getNum();
	question["level"].Integer() = level;
	question["creatures"] = offered(*dwelling);
	ask(questionID, std::move(question));
}

void BridgeAI::showMarketWindow(const IMarket * market, const CGHeroInstance * visitor, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "market";
	question["market"].Integer() = market->getObjInstanceID().getNum();
	if(visitor)
		question["hero"].Integer() = visitor->id.getNum();
	ask(questionID, std::move(question));
}

void BridgeAI::showUniversityWindow(const IMarket * market, const CGHeroInstance * visitor, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "university";
	question["market"].Integer() = market->getObjInstanceID().getNum();
	if(visitor)
		question["hero"].Integer() = visitor->id.getNum();
	ask(questionID, std::move(question));
}

void BridgeAI::showTavernWindow(const CGObjectInstance * object, const CGHeroInstance * visitor, QuestionID questionID)
{
	JsonNode question;
	question["kind"].String() = "tavern";
	question["object"].Integer() = object->id.getNum();
	if(visitor)
		question["hero"].Integer() = visitor->id.getNum();
	ask(questionID, std::move(question));
}

void BridgeAI::showWorldViewEx(const std::vector<ObjectPosInfo> & objectPositions, bool showTerrain)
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

std::optional<BattleAction> BridgeAI::makeSurrenderRetreatDecision(const BattleID & battleID, const BattleStateInfoForRetreat & battleState)
{
	return std::nullopt;
}

void BridgeAI::heroVisit(const CGHeroInstance * visitor, const CGObjectInstance * visitedObj, bool start)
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

void BridgeAI::playerBlocked(int reason, bool start)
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

void BridgeAI::battleStart(const BattleID & battleID, const CCreatureSet * army1, const CCreatureSet * army2, int3 tile, const CGHeroInstance * hero1, const CGHeroInstance * hero2, BattleSide side, bool replayAllowed)
{
	{
		std::scoped_lock lock(mx);
		battle = BattleState::ONGOING;
		++battlesStarted;
		changed.notify_all();
	}
	CAdventureAI::battleStart(battleID, army1, army2, tile, hero1, hero2, side, replayAllowed);
}

void BridgeAI::battleEnd(const BattleID & battleID, const BattleResult * br, QuestionID questionID)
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

void BridgeAI::battleEnded()
{
	std::scoped_lock lock(mx);
	battle = BattleState::NONE;
	changed.notify_all();
}

void BridgeAI::requestSent(const CPackForServer * pack, int requestID)
{
	// The barrier is not the action being reported.
	if(std::this_thread::get_id() != workerID || dynamic_cast<const SaveLocalState *>(pack))
		return;
	std::scoped_lock lock(mx);
	lastSent = requestID;
	lastSentType = typeid(*pack).name();
}

void BridgeAI::requestRealized(PackageApplied * pa)
{
	std::scoped_lock lock(mx);
	realized[pa->requestID] = pa->result;
	while(realized.size() > MAX_REALIZED)
		realized.erase(realized.begin());
	changed.notify_all();
}

void BridgeAI::questionResolved(QuestionID questionID)
{
	std::scoped_lock lock(mx);
	questions.erase(questionID);
	changed.notify_all();
}

void BridgeAI::stopWorker()
{
	{
		std::scoped_lock lock(mx);
		stopping = true;
		changed.notify_all();
	}
	if(worker.joinable() && std::this_thread::get_id() != workerID)
		worker.join();
}

void BridgeAI::work()
{
	setThreadName("bridgeAI");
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
			logAi->error("Bridge AI: %s failed: %s", job.method, e.what());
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

JsonNode BridgeAI::run(const std::string & method, const JsonNode & params)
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

BridgeAI::Action BridgeAI::begin()
{
	std::scoped_lock lock(mx);
	lastSent = 0;
	lastSentType.clear();
	collecting = true;
	messages.clear();
	shown.clear();
	viewed.reset();
	return Action{battlesStarted, act->getResourceAmount()};
}

void BridgeAI::settle(Action & action)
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

void BridgeAI::barrier()
{
	// The local state goes back unchanged: the server stores it and changes nothing else.
	const PlayerState * state = act->getPlayerState(playerID);
	act->saveLocalState(state && state->playerLocalSettings ? *state->playerLocalSettings : JsonNode());
}

std::optional<std::string> BridgeAI::failure() const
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

bool BridgeAI::together(const CArmedInstance * first, const CArmedInstance * second) const
{
	if(first == second)
		return true;
	auto inTown = [](const CArmedInstance * place, const CArmedInstance * hero)
	{
		const auto * town = dynamic_cast<const CGTownInstance *>(place);
		return town && (town->getVisitingHero() == hero || town->getGarrisonHero() == hero);
	};
	if(inTown(first, second) || inTown(second, first))
		return true;
	const auto * firstHero = dynamic_cast<const CGHeroInstance *>(first);
	const auto * secondHero = dynamic_cast<const CGHeroInstance *>(second);
	if(firstHero && secondHero && firstHero->getVisitedTown() && firstHero->getVisitedTown() == secondHero->getVisitedTown())
		return true;
	// An open exchange or garrison query allows a trade between its two armies.
	std::scoped_lock lock(mx);
	for(const auto & [questionID, question] : questions)
	{
		std::vector<si64> ids;
		if(question["kind"].String() == "exchange")
			for(const JsonNode & hero : question["heroes"].Vector())
				ids.push_back(hero.Integer());
		else if(question["kind"].String() == "garrison")
			ids = {question["army"].Integer(), question["hero"].Integer()};
		if(vstd::contains(ids, first->id.getNum()) && vstd::contains(ids, second->id.getNum()))
			return true;
	}
	return false;
}

JsonNode BridgeAI::outcome(const Action & action)
{
	std::scoped_lock lock(mx);
	collecting = false;
	JsonNode result;
	const auto reason = failure();
	result["done"].Bool() = !reason;
	if(reason)
		result["reason"].String() = *reason;
	const ResourceSet after = act->getResourceAmount();
	result["resources"] = resourceAmounts(after);
	result["change"] = cost(after - action.resourcesBefore);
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

JsonNode BridgeAI::perform(const std::function<void()> & request)
{
	Action action = begin();
	request();
	settle(action);
	return outcome(action);
}

void BridgeAI::requireTurn() const
{
	if(!act->isPlayerMakingTurn(playerID))
		throw RequestError{"not_your_turn", "it is not " + playerID.toString() + "'s turn"};
}

const CGHeroInstance * BridgeAI::ownHero(const JsonNode & id) const
{
	const ObjectInstanceID heroID = objectID(id, "hero");
	const CGHeroInstance * hero = act->getHero(heroID);
	if(!hero || hero->getOwner() != playerID)
		throw RequestError{"bad_hero", "no hero " + std::to_string(heroID.getNum()) + " of this player; see snapshot"};
	return hero;
}

const CGTownInstance * BridgeAI::ownTown(const JsonNode & id) const
{
	const ObjectInstanceID townID = objectID(id, "town");
	const CGTownInstance * town = act->getTown(townID);
	if(!town || town->getOwner() != playerID)
		throw RequestError{"bad_object", "no town " + std::to_string(townID.getNum()) + " of this player; see snapshot"};
	return town;
}

const CArmedInstance * BridgeAI::ownArmy(const JsonNode & id) const
{
	const ObjectInstanceID armyID = objectID(id, "army");
	const auto * army = dynamic_cast<const CArmedInstance *>(act->tryGetObj(armyID));
	if(!army)
		throw RequestError{"bad_object", "no army " + std::to_string(armyID.getNum())};
	if(army->getOwner() == playerID)
	{
		// The town window shows the garrison hero's army as the town's garrison (getUpperArmy).
		if(const auto * town = dynamic_cast<const CGTownInstance *>(army))
			return town->getUpperArmy();
		return army;
	}
	// An open garrison or exchange lets the player reach the other army too.
	std::scoped_lock lock(mx);
	for(const auto & [questionID, question] : questions)
	{
		const std::string & kind = question["kind"].String();
		if(kind == "garrison" && question["army"].Integer() == armyID.getNum())
			return army;
		if(kind == "exchange")
		{
			const auto & heroes = question["heroes"].Vector();
			if(std::any_of(heroes.begin(), heroes.end(), [&armyID](const JsonNode & hero) { return hero.Integer() == armyID.getNum(); }))
				return army;
		}
	}
	throw RequestError{"bad_object", "army " + std::to_string(armyID.getNum()) + " is not this player's"};
}

JsonNode BridgeAI::answer(const JsonNode & params)
{
	if(!params["query"].isNumber())
		throw badRequest("answer needs params.query, a query id");
	const QuestionID questionID(static_cast<int32_t>(params["query"].Integer()));
	JsonNode question;
	{
		std::scoped_lock lock(mx);
		auto found = questions.find(questionID);
		if(found == questions.end())
			throw RequestError{"bad_query", "no open query " + std::to_string(questionID.getNum()) + "; see queries"};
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
			const bool offered = std::any_of(objects.begin(), objects.end(), [&choice](const JsonNode & object)
			{
				return object["id"].Integer() == choice.Integer();
			});
			if(!offered)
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
		// Queries without a QuestionResolved pack close with the answer. Erased before settle(): an open
		// query ends its wait, so a battle the answer starts would not be waited for.
		if(!failure())
			questions.erase(questionID);
	});
}

JsonNode BridgeAI::moveHero(const JsonNode & params)
{
	const CGHeroInstance * mover = ownHero(params["hero"]);
	const ObjectInstanceID heroID = mover->id;
	if(mover->isGarrisoned())
		throw notAllowed("hero " + std::to_string(heroID.getNum()) + " is in the garrison of a town and cannot move: swap_garrison moves it out to the town's gate first");
	int3 to = parsePosition(params["to"], "to");
	if(!act->isInTheMap(to))
		throw badRequest("to is outside the map");

	std::optional<int3> toward;
	if(params["toward"].Bool() && act->getHero(heroID)->visitablePos() != to)
	{
		const CGHeroInstance * hero = act->getHero(heroID);
		PathfinderCache pathfinder(act.get(), PathfinderOptions(*act));
		const std::shared_ptr<const CPathsInfo> paths = pathfinder.getPathsInfo(hero);
		CGPath path;
		if(!paths->getPath(path, to))
		{
			const auto nearest = nearestStep(*act, *paths, to, hero->visitablePos());
			if(!nearest)
				throw notAllowed("hero " + std::to_string(heroID.getNum()) + " can reach no tile nearer to " + where(to) + " than " + where(hero->visitablePos())
					+ ", where it stands: " + wallsReason(*act, hero->visitablePos(), to));
			toward = to;
			to = *nearest;
		}
	}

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
				throw notAllowed("hero " + std::to_string(heroID.getNum()) + " knows no way to " + where(to) + ": " + wallsReason(*act, hero->visitablePos(), to));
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
			// Batched as the player's client does: one request per stretch that ends before a
			// teleport, a new turn, a change of layer, a guard's zone or a visitable object.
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
		if(hero && hero->visitablePos() == before && hero->movementPointsRemaining() == movementBefore)
		{
			std::scoped_lock lock(mx);
			if(questions.empty())
			{
				stopped = "blocked";
				break;
			}
		}
	}

	JsonNode result = outcome(action);
	// A hero that is gone after a request lost a battle or left the map: the walk happened.
	const bool done = moved || stopped == "arrived" || (stopped == "hero_gone" && requests > 0);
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
		result["threats"] = threats(*act, hero->visitablePos());
	}
	result["stopped"].String() = stopped;
	if(toward)
	{
		result["toward"] = position(*toward);
		result["target"] = position(to);
	}
	return result;
}

JsonNode BridgeAI::endTurn()
{
	return perform([this]()
	{
		act->endTurn();
	});
}

JsonNode BridgeAI::build(const JsonNode & params)
{
	const CGTownInstance * town = ownTown(params["town"]);
	if(!params["building"].isString())
		throw badRequest("build needs params.building, a building key from the town's can_build");
	if(town->built >= act->getSettings().getInteger(EGameSettings::TOWNS_BUILDINGS_PER_TURN_CAP))
		throw notAllowed("the town has built today already");
	const std::string & key = params["building"].String();
	std::optional<BuildingID> building;
	for(const auto & [id, each] : town->getTown()->buildings)
		if(each->getJsonKey() == key)
			building = id;
	if(!building)
		throw badRequest("no building " + key + " in this town's faction");
	if(!canOrder(*town, *town->getTown()->buildings.at(*building)))
		throw notAllowed(key + " cannot be ordered: it comes with other buildings, or needs a hero with the Grail in the town");
	const EBuildingState state = act->canBuildStructure(town, *building);
	if(state != EBuildingState::ALLOWED)
		throw notAllowed("cannot build " + key + ": " + buildingProblem(state));
	return perform([&]()
	{
		act->buildBuilding(town, *building);
	});
}

JsonNode BridgeAI::recruit(const JsonNode & params)
{
	const ObjectInstanceID fromID = objectID(params["from"], "from");
	const auto * dwelling = dynamic_cast<const CGDwelling *>(act->tryGetObj(fromID));
	if(!dwelling)
		throw RequestError{"bad_object", "object " + std::to_string(fromID.getNum()) + " is not a town or dwelling the player sees"};
	if(!params["creature"].isString())
		throw badRequest("recruit needs params.creature, a creature key or name (singular or plural)");
	if(!params["count"].isNumber() || params["count"].Integer() < 1)
		throw badRequest("count must be at least 1");
	const auto count = static_cast<ui32>(params["count"].Integer());

	// Every creature the dwelling offers, base creatures too, which a town's recruits leave out.
	std::vector<std::pair<CreatureID, ui32>> forHire;
	for(const auto & [amount, creatures] : dwelling->creatures)
		for(const CreatureID & each : creatures)
			forHire.emplace_back(each, amount);
	const auto found = byName<std::pair<CreatureID, ui32>>(params["creature"].String(), forHire, [](const std::pair<CreatureID, ui32> & each)
	{
		const CCreature * creature = each.first.toCreature();
		return std::vector<std::string>{creature->getJsonKey(), unscoped(creature->getJsonKey()), creature->getNameSingularTranslated(), creature->getNamePluralTranslated()};
	});
	if(!found)
	{
		std::vector<std::string> offered;
		for(const auto & [each, amount] : forHire)
			offered.push_back(each.toCreature()->getNamePluralTranslated() + " (" + each.toCreature()->getNameSingularTranslated() + ", " + each.toCreature()->getJsonKey() + "): " + std::to_string(amount));
		throw notAllowed(params["creature"].String() + " is not for hire there; for hire: " + (offered.empty() ? std::string("nothing") : boost::algorithm::join(offered, ", ")));
	}
	const std::optional<CreatureID> creatureID = found->first;
	const ui32 available = found->second;
	const std::string key = creatureID->toCreature()->getNamePluralTranslated();
	if(count > available)
		throw notAllowed("only " + std::to_string(available) + " " + key + " are for hire there");
	const ResourceSet price = creatureID->toCreature()->getFullRecruitCost() * count;
	if(!act->getResourceAmount().canAfford(price))
		throw notAllowed("the player cannot afford " + std::to_string(count) + " " + key);

	const auto * town = dynamic_cast<const CGTownInstance *>(dwelling);
	const CArmedInstance * destination = nullptr;
	if(!params["to"].isNull())
	{
		destination = ownArmy(params["to"]);
		if(town && destination != town && destination != town->getGarrisonHero() && destination != town->getVisitingHero())
			throw notAllowed("army " + std::to_string(destination->id.getNum()) + " is not in " + translated(town->getNameTextID())
				+ ": a hero recruits there from its garrison, or while visiting it, standing on the town's position " + where(town->visitablePos()));
	}
	else if(town)
		destination = town->getUpperArmy();
	else
	{
		std::scoped_lock lock(mx);
		for(const auto & [questionID, question] : questions)
			if(question["kind"].String() == "recruitment" && question["dwelling"].Integer() == fromID.getNum())
				destination = dynamic_cast<const CArmedInstance *>(act->tryGetObj(ObjectInstanceID(static_cast<int32_t>(question["army"].Integer()))));
		if(!destination)
			throw badRequest("from a dwelling on the map, params.to names the hero, or a recruitment query must be open");
	}
	if(destination->getSlotFor(*creatureID) == SlotID())
		throw notAllowed("army " + std::to_string(destination->id.getNum()) + " has no free slot for " + key);

	return perform([&]()
	{
		act->recruitCreatures(dwelling, destination, *creatureID, count);
	});
}

JsonNode BridgeAI::recruitHero(const JsonNode & params)
{
	const ObjectInstanceID placeID = objectID(params["town"], "town");
	const ObjectInstanceID heroID = objectID(params["hero"], "hero");
	// A town of the player's, or a tavern on the map while its question is open (a hero visits it).
	const CGObjectInstance * place = nullptr;
	const CGTownInstance * town = act->getTown(placeID);
	if(town && town->getOwner() == playerID)
	{
		if(!town->hasBuilt(BuildingID::TAVERN))
			throw notAllowed("the town has no tavern");
		if(town->getVisitingHero())
			throw notAllowed("a hero stands in the town's gate");
		place = town;
	}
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
		throw RequestError{"bad_hero", "hero " + std::to_string(heroID.getNum()) + " is not for hire; see the snapshot's tavern"};
	if(act->getResourceAmount(EGameResID::GOLD) < GameConstants::HERO_GOLD_COST)
		throw notAllowed("a hero costs " + std::to_string(GameConstants::HERO_GOLD_COST) + " gold");
	const auto & gameSettings = act->getSettings();
	if(act->getHeroCount(playerID, false) >= gameSettings.getInteger(EGameSettings::HEROES_PER_PLAYER_ON_MAP_CAP)
		|| act->getHeroCount(playerID, true) >= gameSettings.getInteger(EGameSettings::HEROES_PER_PLAYER_TOTAL_CAP))
		throw notAllowed("the player has as many heroes as the map allows");
	return perform([&]()
	{
		act->recruitHero(place, hero);
	});
}

JsonNode BridgeAI::moveStack(const JsonNode & params)
{
	const JsonNode & from = params["from"];
	const JsonNode & to = params["to"];
	const CArmedInstance * source = ownArmy(from["army"]);
	const CArmedInstance * destination = ownArmy(to["army"]);
	if(!from["slot"].isNumber())
		throw badRequest("from.slot must be a slot number");
	if(!together(source, destination))
		throw notAllowed("armies " + std::to_string(source->id.getNum()) + " and " + std::to_string(destination->id.getNum())
			+ " are not together: a hero trades stacks with a town while in its garrison or standing on its entrance, and with another hero in the same town or while they meet");
	const SlotID sourceSlot(static_cast<int32_t>(from["slot"].Integer()));
	const CStackInstance * stack = source->getStackPtr(sourceSlot);
	if(!stack)
		throw badRequest("army " + std::to_string(source->id.getNum()) + " has no stack in slot " + std::to_string(sourceSlot.getNum()));
	const int whole = stack->getCount();
	const int count = params["count"].isNull() ? whole : static_cast<int>(params["count"].Integer());
	if(count < 1 || count > whole)
		throw badRequest("count must be from 1 to " + std::to_string(whole));

	SlotID targetSlot;
	if(to["slot"].isNumber())
		targetSlot = SlotID(static_cast<int32_t>(to["slot"].Integer()));
	else
		targetSlot = destination->getSlotFor(stack->getCreatureID());
	if(!targetSlot.validSlot())
		throw notAllowed("army " + std::to_string(destination->id.getNum()) + " has no free slot for that stack");
	if(source == destination && targetSlot == sourceSlot)
		throw badRequest("the stack is in that slot already");

	const CStackInstance * there = destination->getStackPtr(targetSlot);
	const bool swaps = there && there->getCreatureID() != stack->getCreatureID();
	if(count < whole && swaps)
		throw notAllowed("part of a stack can join only an empty slot or the same creature");
	if(source != destination && count == whole && !swaps && source->stacksCount() == 1 && source->needsLastStack())
		throw notAllowed("army " + std::to_string(source->id.getNum()) + " keeps at least one creature: move fewer than "
			+ std::to_string(whole) + ", or give it another stack first");

	return perform([&]()
	{
		if(count == whole)
			act->mergeOrSwapStacks(source, destination, sourceSlot, targetSlot);
		else
			act->splitStack(source, destination, sourceSlot, targetSlot, count + (there ? there->getCount() : 0));
	});
}

JsonNode BridgeAI::upgrade(const JsonNode & params)
{
	const CArmedInstance * army = ownArmy(params["army"]);
	if(!params["slot"].isNumber())
		throw badRequest("slot must be a slot number");
	const SlotID slot(static_cast<int32_t>(params["slot"].Integer()));
	const CStackInstance * stack = army->getStackPtr(slot);
	if(!stack)
		throw badRequest("no stack in slot " + std::to_string(slot.getNum()));
	UpgradeInfo info(stack->getCreatureID());
	act->fillUpgradeInfo(army, slot, info);
	if(!info.canUpgrade())
		throw notAllowed("that stack cannot be upgraded here");
	CreatureID target = info.getUpgrade();
	if(params["to"].isString())
	{
		const auto & upgrades = info.getAvailableUpgrades();
		auto found = std::find_if(upgrades.begin(), upgrades.end(), [&params](const CreatureID & each)
		{
			return each.toCreature()->getJsonKey() == params["to"].String();
		});
		if(found == upgrades.end())
			throw notAllowed(params["to"].String() + " is not an upgrade on offer for that stack");
		target = *found;
	}
	if(!act->getResourceAmount().canAfford(info.getUpgradeCostsFor(target) * stack->getCount()))
		throw notAllowed("the player cannot afford the upgrade");
	return perform([&]()
	{
		act->upgradeCreature(army, slot, target);
	});
}

JsonNode BridgeAI::swapGarrison(const JsonNode & params)
{
	const CGTownInstance * town = ownTown(params["town"]);
	if(!town->getGarrisonHero() && !town->getVisitingHero())
		throw notAllowed("no hero is in the town");
	JsonNode result = perform([&]()
	{
		act->swapGarrisonHero(town);
	});
	// Who stands where after the swap.
	const auto hero = [](const CGHeroInstance * each)
	{
		JsonNode node;
		if(each)
		{
			node["hero"].Integer() = each->id.getNum();
			node["name"].String() = heroName(*each);
		}
		return node;
	};
	result["garrison"] = hero(town->getGarrisonHero());
	result["visiting"] = hero(town->getVisitingHero());
	return result;
}

JsonNode BridgeAI::dismissHero(const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(params["hero"]);
	return perform([&]()
	{
		act->dismissHero(hero);
	});
}

JsonNode BridgeAI::trade(const JsonNode & params)
{
	const ObjectInstanceID marketID = objectID(params["market"], "market");
	const auto * market = dynamic_cast<const IMarket *>(act->tryGetObj(marketID));
	if(!market || !market->allowsTrade(EMarketMode::RESOURCE_RESOURCE))
		throw RequestError{"bad_object", "object " + std::to_string(marketID.getNum()) + " is not a market for resources"};
	const auto give = parseResource(params["give"].String());
	const auto take = parseResource(params["take"].String());
	if(!give || !take || *give == *take)
		throw badRequest("give and take are two different resources, such as \"wood\" and \"gold\"");
	if(!params["amount"].isNumber() || params["amount"].Integer() < 1)
		throw badRequest("amount must be at least 1");
	const auto amount = static_cast<ui32>(params["amount"].Integer());
	if(act->getResourceAmount()[*give] < static_cast<int>(amount))
		throw notAllowed("the player has less than " + std::to_string(amount) + " " + params["give"].String());
	// The server trades whole lots only and refuses an amount that leaves a remainder.
	int lot = 0;
	int lotGets = 0;
	if(!market->getOffer(give->getNum(), take->getNum(), lot, lotGets, EMarketMode::RESOURCE_RESOURCE) || lot < 1)
		throw notAllowed("this market does not trade " + params["give"].String() + " for " + params["take"].String());
	if(amount % lot != 0)
		throw notAllowed("this market gives " + std::to_string(lotGets) + " " + params["take"].String() + " for every " + std::to_string(lot) + " "
			+ params["give"].String() + ", so amount must be a multiple of " + std::to_string(lot));

	const CGHeroInstance * hero = nullptr;
	{
		std::scoped_lock lock(mx);
		for(const auto & [questionID, question] : questions)
			if(question["kind"].String() == "market" && question["market"].Integer() == marketID.getNum() && question["hero"].isNumber())
				hero = act->getHero(ObjectInstanceID(static_cast<int32_t>(question["hero"].Integer())));
	}
	JsonNode result = perform([&]()
	{
		act->trade(marketID, EMarketMode::RESOURCE_RESOURCE, TradeItemSell(*give), TradeItemBuy(*take), amount, hero);
	});
	if(result["done"].Bool())
	{
		result["gave"][params["give"].String()].Integer() = amount;
		result["got"][params["take"].String()].Integer() = static_cast<si64>(amount / lot) * lotGets;
	}
	return result;
}

JsonNode BridgeAI::buyArtifact(const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(params["hero"]);
	if(!params["artifact"].isString())
		throw badRequest("buy_artifact needs params.artifact, an artifact key such as core:spellBook, or its name");
	const CArtifact * artifact = artifactNamed(params["artifact"].String());
	if(!artifact)
		throw badRequest("no artifact " + params["artifact"].String() + "; give a key such as core:spellBook or core:ballista, or an artifact's name");
	if(!params["market"].isNull())
		return buyAtMarket(hero, artifact, params["market"]);
	return buyInTown(hero, artifact);
}

JsonNode BridgeAI::buyInTown(const CGHeroInstance * hero, const CArtifact * artifact)
{
	// Sends BuyArtifact: the mage guild's spellbook or the blacksmith's war machine, as the town window offers them.
	const std::string name = heroName(*hero);
	const std::string artifactName = artifact->getNameTranslated();
	const bool spellbook = artifact->getId() == ArtifactID::SPELLBOOK;
	const CGTownInstance * town = hero->getVisitedTown();
	if(!town)
		throw notAllowed(name + " is not in a town: " + (spellbook ? "a spellbook is sold in a town with a mage guild" : "war machines are sold at a town's blacksmith")
			+ ", to a hero visiting it or in its garrison");
	const std::string townName = objectName(*town);
	if(town->getOwner() != playerID)
		throw notAllowed(townName + " is not " + playerID.toString() + "'s town");
	const int gold = act->getResourceAmount(GameResID::GOLD);
	int price = 0;
	if(spellbook)
	{
		if(!town->hasBuilt(BuildingID::MAGES_GUILD_1))
			throw notAllowed(townName + " has no mage guild");
		if(hero->hasSpellbook())
			throw notAllowed(name + " already has a spellbook");
		price = GameConstants::SPELLBOOK_GOLD_COST;
		if(gold < price)
			throw notAllowed("a spellbook costs " + thousands(price) + " gold; " + playerID.toString() + " has " + thousands(gold));
		if(hero->isCampaignYog())
			throw notAllowed(name + " has given up magic and cannot carry a spellbook");
	}
	else
	{
		if(artifact->getWarMachine() == CreatureID::NONE)
			throw notAllowed(artifactName + " is not sold at a town's blacksmith, which sells war machines; buy_artifact with market buys other artifacts at a Black Market or an Artifact Merchant");
		if(!town->isWarMachineAvailable(artifact->getId()))
			throw notAllowed(townName + "'s blacksmith does not sell a " + artifactName);
		if(!hero->canRecruitWarMachine(artifact->getId()))
			throw notAllowed(name + " already has a " + artifactName);
		price = static_cast<int>(artifact->getPrice());
		if(gold < price)
			throw notAllowed("a " + artifactName + " costs " + thousands(price) + " gold; " + playerID.toString() + " has " + thousands(gold));
	}

	const ObjectInstanceID heroID = hero->id;
	const std::set<SpellID> known = hero->getSpellsInSpellbook();
	JsonNode result = perform([&]()
	{
		act->buyArtifact(hero, artifact->getId());
	});
	hero = act->getHero(heroID);
	const bool bought = hero && (spellbook ? hero->hasSpellbook() : hero->hasArt(artifact->getId(), true));
	if(!bought)
	{
		result["done"].Bool() = false;
		if(!result.Struct().count("reason"))
			result["reason"].String() = "refused";
		return result;
	}
	JsonNode & entry = result["bought"];
	entry["artifact"].String() = artifact->getJsonKey();
	entry["name"].String() = artifactName;
	entry["cost"]["gold"].Integer() = price;
	// The server teaches the guild's spells the hero's Wisdom allows (giveSpells) with the book.
	JsonVector & learned = result["learned"].Vector();
	for(const SpellID & spell : hero->getSpellsInSpellbook())
		if(!known.count(spell))
			learned.push_back(spellJson(spell));
	result["hero"] = heroDetails(*act, *hero);
	return result;
}

JsonNode BridgeAI::buyAtMarket(const CGHeroInstance * hero, const CArtifact * artifact, const JsonNode & marketParam)
{
	// Sends TradeOnMarketplace in RESOURCE_ARTIFACT mode, gold for one artifact, as the market window does.
	const std::string name = heroName(*hero);
	const std::string artifactName = artifact->getNameTranslated();
	const ObjectInstanceID marketID = objectID(marketParam, "market");
	const CGObjectInstance * object = act->tryGetObj(marketID);
	if(!object)
		throw RequestError{"bad_object", "no object " + std::to_string(marketID.getNum()) + " the player sees"};
	const auto * market = dynamic_cast<const IMarket *>(object);
	const auto * town = dynamic_cast<const CGTownInstance *>(object);
	const std::string place = objectName(*object);
	if(!market || !market->allowsTrade(EMarketMode::RESOURCE_ARTIFACT))
		throw notAllowed(place + " does not sell artifacts" + (town ? std::string(" (it needs an Artifact Merchant)") : std::string()));
	if(town)
	{
		if(town->getOwner() != playerID)
			throw notAllowed(place + " is not " + playerID.toString() + "'s town");
		if(hero->getVisitedTown() != town)
			throw notAllowed(name + " must be in " + place + " (visiting or in the garrison) to buy there");
	}
	else if(!object->visitableAt(hero->visitablePos()))
		throw notAllowed(name + " must stand at the " + place + " (visit it with move_hero)");

	const JsonNode goods = artifactGoods(*market);
	const JsonVector & list = goods.Vector();
	const bool forSale = std::any_of(list.begin(), list.end(), [artifact](const JsonNode & each)
	{
		return each["artifact"].String() == artifact->getJsonKey();
	});
	if(!forSale)
	{
		std::vector<std::string> offered;
		for(const JsonNode & each : list)
			offered.push_back(each["name"].String() + " " + thousands(each["cost"]["gold"].Integer()) + " gold");
		throw notAllowed(artifactName + " is not for sale there; for sale: " + (offered.empty() ? std::string("nothing") : boost::algorithm::join(offered, ", ")));
	}
	const int price = artifactPrice(*market, artifact->getId()).value_or(0);
	const int gold = act->getResourceAmount(GameResID::GOLD);
	if(gold < price)
		throw notAllowed(artifactName + " costs " + thousands(price) + " gold here; " + playerID.toString() + " has " + thousands(gold));
	if(!artifact->canBePutAt(hero))
		throw notAllowed(name + " has no room for " + artifactName);

	const ObjectInstanceID heroID = hero->id;
	const std::set<ArtifactInstanceID> before = artifactIds(*hero);
	JsonNode result = perform([&]()
	{
		act->trade(marketID, EMarketMode::RESOURCE_ARTIFACT, TradeItemSell(GameResID(GameResID::GOLD)), TradeItemBuy(artifact->getId()), 1, hero);
	});
	hero = act->getHero(heroID);
	// The server puts it in the first free slot it fits, else the backpack: the new instance tells where.
	std::optional<ArtifactPosition> to;
	if(hero)
	{
		for(const ArtifactInstanceID & id : artifactIds(*hero))
		{
			const CArtifactInstance * instance = hero->getArtByInstanceId(id);
			if(!before.count(id) && instance && instance->getTypeId() == artifact->getId())
				to = artifactSlot(*hero, id);
		}
	}
	if(!to)
	{
		result["done"].Bool() = false;
		if(!result.Struct().count("reason"))
			result["reason"].String() = "refused";
		return result;
	}
	JsonNode & entry = result["bought"];
	entry["artifact"].String() = artifact->getJsonKey();
	entry["name"].String() = artifactName;
	entry["cost"]["gold"].Integer() = price;
	entry["to"].String() = slotName(*to);
	result["hero"] = heroDetails(*act, *hero);
	return result;
}

JsonNode BridgeAI::moveArtifact(const JsonNode & params)
{
	// Sends ExchangeArtifacts with both places resolved, never FIRST_AVAILABLE: the server's moveArtifact checks
	// less than the artifact window, and can answer true having done nothing.
	const CGHeroInstance * hero = ownHero(params["hero"]);
	const CGHeroInstance * receiver = params["to_hero"].isNull() ? hero : ownHero(params["to_hero"]);
	const bool handOver = receiver != hero;
	const std::string name = heroName(*hero);
	const std::string receiverName = heroName(*receiver);
	if(handOver && !together(hero, receiver))
		throw notAllowed(name + " and " + receiverName + " must meet (one steps onto the other, which opens an exchange question) or share a town (one visiting, one in the garrison)");
	if(!params["artifact"].isString())
		throw badRequest("move_artifact needs params.artifact: a worn slot such as feet, a backpack place such as backpack:0, or an artifact's key or name");
	const std::string & wanted = params["artifact"].String();

	// The source: a slot by name, else the hero's first worn copy, else the first in his backpack.
	std::optional<ArtifactPosition> from = slotByName(wanted);
	if(!from)
	{
		std::vector<ArtifactPosition> carried;
		for(const auto & [slot, info] : hero->artifactsWorn)
			if(info.getArt() && !info.locked)
				carried.push_back(slot);
		for(std::size_t index = 0; index < hero->artifactsInBackpack.size(); ++index)
			carried.emplace_back(ArtifactPosition::BACKPACK_START + static_cast<int>(index));
		from = byName<ArtifactPosition>(wanted, carried, [hero](const ArtifactPosition & slot)
		{
			const CArtifactInstance * instance = hero->getArt(slot);
			if(!instance)
				return std::vector<std::string>{};
			const CArtifact * type = instance->getType();
			return std::vector<std::string>{type->getJsonKey(), unscoped(type->getJsonKey()), type->getNameTranslated()};
		});
		if(!from)
			throw notAllowed(name + " has no " + wanted + "; " + artifactsText(*hero));
	}
	const ArtSlotInfo * fromInfo = hero->getSlot(*from);
	if(fromInfo && fromInfo->locked && fromInfo->getArt())
		throw notAllowed(slotName(*from) + " is held by the combined " + fromInfo->getArt()->getType()->getNameTranslated() + "; move that instead");
	const CArtifactInstance * moving = hero->getArt(*from);
	if(!moving)
		throw notAllowed(name + " has nothing in " + slotName(*from) + "; " + artifactsText(*hero));
	if(vstd::contains(ArtifactUtils::unmovableSlots(), *from))
		throw notAllowed("the spellbook and the catapult stay with their hero");

	// The destination: a slot, the backpack, or the first free slot it fits, else the backpack.
	const CArtifact * type = moving->getType();
	const std::string artifactName = type->getNameTranslated();
	const bool fromBackpack = ArtifactUtils::isSlotBackpack(*from);
	const ArtifactPosition backpackEnd(ArtifactPosition::BACKPACK_START + static_cast<int>(receiver->artifactsInBackpack.size()));
	const bool wearable = type->getPossibleSlots().count(ArtBearer::HERO) > 0;
	ArtifactPosition to = ArtifactPosition::PRE_FIRST;
	if(params["to"].isNull())
	{
		// A hero's own worn artifact has its slot already: without a destination it goes to his backpack.
		if(wearable && (handOver || fromBackpack))
			to = ArtifactUtils::getArtEquippedPosition(receiver, type->getId());
		if(to == ArtifactPosition::PRE_FIRST)
			to = backpackEnd;
	}
	else
	{
		if(!params["to"].isString())
			throw badRequest("to is a worn slot such as feet, or backpack");
		const std::string & target = params["to"].String();
		if(target == "backpack")
			to = backpackEnd;
		else if(const auto slot = slotByName(target))
			to = ArtifactUtils::isSlotBackpack(*slot) ? backpackEnd : *slot;
		else
			throw badRequest("no slot " + target + "; slots: head, shoulders, neck, right_hand, left_hand, torso, right_ring, left_ring, feet, misc1 to misc5, mach1 to mach3, or backpack");
	}

	const bool toBackpack = ArtifactUtils::isSlotBackpack(to);
	const CArtifactInstance * occupant = nullptr;
	if(toBackpack)
	{
		if(!handOver && fromBackpack)
			throw notAllowed(artifactName + " is already in " + name + "'s backpack (" + slotName(*from) + ")");
		if(type->isBig())
			throw notAllowed("war machines cannot go in the backpack");
		if(!ArtifactUtils::isBackpackFreeSlots(receiver))
			throw notAllowed(receiverName + "'s backpack is full");
	}
	else
	{
		if(!handOver && to == *from)
			throw notAllowed(artifactName + " is already on " + slotName(to));
		const ArtSlotInfo * toInfo = receiver->getSlot(to);
		if(toInfo && toInfo->locked && toInfo->getArt())
			throw notAllowed(slotName(to) + " is held by the combined " + toInfo->getArt()->getType()->getNameTranslated() + "; move that first");
		if(vstd::contains(ArtifactUtils::unmovableSlots(), to))
			throw notAllowed("the spellbook and the catapult stay with their hero");
		if(!type->canBePutAt(receiver, to, true))
		{
			std::vector<std::string> fits;
			if(wearable)
				for(const ArtifactPosition & slot : type->getPossibleSlots().at(ArtBearer::HERO))
					fits.push_back(slotName(slot));
			if(vstd::contains(fits, slotName(to)))
				throw notAllowed(artifactName + " cannot go to " + slotName(to) + ": a combined artifact needs the slots of its parts free too");
			throw notAllowed(artifactName + " fits only: " + (fits.empty() ? std::string("the backpack") : boost::algorithm::join(fits, ", ")));
		}
		occupant = receiver->getArt(to);
		if(occupant && !occupant->getType()->canBePutAt(hero, *from, true))
			throw notAllowed(occupant->getType()->getNameTranslated() + " cannot go to " + slotName(*from) + "'s place; move it to the backpack first");
	}

	const ObjectInstanceID heroID = hero->id;
	const ObjectInstanceID receiverID = receiver->id;
	const ArtifactInstanceID movingID = moving->getId();
	const CArtifact * occupantType = occupant ? occupant->getType() : nullptr;
	const std::optional<ArtifactInstanceID> occupantID = occupant ? std::optional<ArtifactInstanceID>(occupant->getId()) : std::nullopt;
	JsonNode result = perform([&]()
	{
		act->swapArtifacts(ArtifactLocation(heroID, *from), ArtifactLocation(receiverID, to));
	});
	hero = act->getHero(heroID);
	receiver = act->getHero(receiverID);
	const std::optional<ArtifactPosition> now = receiver ? artifactSlot(*receiver, movingID) : std::nullopt;
	const bool moved = now && (handOver || *now != *from);
	if(!moved)
	{
		result["done"].Bool() = false;
		if(!result.Struct().count("reason"))
			result["reason"].String() = "refused";
	}
	else
	{
		JsonNode & entry = result["moved"];
		entry["artifact"].String() = type->getJsonKey();
		entry["name"].String() = artifactName;
		entry["from"].String() = slotName(*from);
		entry["to"].String() = slotName(*now);
		if(handOver)
			entry["to_hero"].Integer() = receiverID.getNum();
		const std::optional<ArtifactPosition> back = hero && occupantID ? artifactSlot(*hero, *occupantID) : std::nullopt;
		if(back)
		{
			JsonNode & swapped = entry["swapped"];
			swapped["artifact"].String() = occupantType->getJsonKey();
			swapped["name"].String() = occupantType->getNameTranslated();
			swapped["to"].String() = slotName(*back);
			if(handOver)
				swapped["hero"].Integer() = heroID.getNum();
		}
	}
	JsonVector & heroes = result["heroes"].Vector();
	if(hero)
		heroes.push_back(heroDetails(*act, *hero));
	if(handOver && receiver)
		heroes.push_back(heroDetails(*act, *receiver));
	return result;
}

int3 BridgeAI::spellTarget(const CGHeroInstance * hero, const CSpell * spell, const JsonNode & params) const
{
	const IAdventureSpellMechanics & mechanics = spell->getAdventureMechanics();
	const std::string name = heroName(*hero);
	const std::string spellName = spell->getNameTranslated();

	// Dimension Door and Scuttle Boat: a tile the spell book's cursor could click.
	if(const auto * ranged = mechanics.getEffectAs<AdventureSpellRangedEffect>(hero))
	{
		if(params["at"].isNull())
			throw badRequest(spellName + " needs a target tile: at");
		const int3 at = parsePosition(params["at"], "at");
		const int3 from = hero->getSightCenter();
		if(!act->isInTheMap(at))
			throw badRequest("at is outside the map");
		// The game's own range check ignores the level, and its tile checks read real tiles under the fog.
		if(at.z != from.z)
			throw notAllowed(spellName + " works on " + name + "'s own map level only");
		if(!act->isVisible(at))
			throw notAllowed(where(at) + " is unexplored: " + spellName + " goes to explored tiles only");
		if(!ranged->isTargetInRange(act.get(), hero, at))
			throw notAllowed(spellName + " reaches " + std::to_string(ranged->getRangeX()) + " tiles east or west and " + std::to_string(ranged->getRangeY())
				+ " north or south of " + name + " at " + where(from) + "; " + where(at) + " is outside");
		spells::detail::ProblemImpl problem;
		if(!mechanics.canBeCastAt(problem, act.get(), hero, at))
		{
			if(mechanics.getEffectAs<DimensionDoorEffect>(hero))
				throw notAllowed(problemText(problem, name + " cannot land on " + where(at) + ": blocked, or across water"));
			throw notAllowed(problemText(problem, "there is no boat at " + where(at)));
		}
		return at;
	}

	const auto * portal = mechanics.getEffectAs<TownPortalEffect>(hero);
	if(!portal)
	{
		if(!params["at"].isNull() || !params["town"].isNull())
			throw badRequest(spellName + " takes no target: leave out at and town");
		return int3(-1, -1, -1);
	}

	// Town Portal: the town is sent as its position, so that no town dialog opens.
	if(!params["at"].isNull())
		throw badRequest(spellName + " takes town, a town id, not at");
	if(hero->movementPointsRemaining() < portal->getMovementPointsRequired())
		throw notAllowed(spellName + " needs " + std::to_string(portal->getMovementPointsRequired()) + " movement points; " + name + " has "
			+ std::to_string(hero->movementPointsRemaining()));
	if(hero->inBoat())
		throw notAllowed(spellName + " is cast on land");
	// The towns of the player's team, as TownRelatedAdventureSpellEffect::getPlayerTeamTowns lists them.
	std::vector<const CGTownInstance *> pool;
	if(const TeamState * team = act->getPlayerTeam(playerID))
		for(const PlayerColor & color : team->players)
			if(const PlayerState * state = act->tryGetPlayerState(color))
				for(const CGTownInstance * town : state->getTowns())
					if(!portal->occupiedTownsSkipped() || !town->getVisitingHero())
						pool.push_back(town);
	const int mastery = hero->getSpellSchoolLevel(spell);
	// "at basic level", or "with no skill in its school" rather than "at none level".
	const std::string level = mastery > 0 ? "at " + masteryName(mastery) + " level" : "with no skill in its school";
	if(portal->townSelectionAllowed())
	{
		std::vector<std::string> free;
		for(const CGTownInstance * town : pool)
			if(!town->getVisitingHero())
				free.push_back(objectName(*town) + " (" + std::to_string(town->id.getNum()) + ")");
		const std::string choices = "yours without a visiting hero: " + (free.empty() ? std::string("none") : boost::algorithm::join(free, ", "));
		if(params["town"].isNull())
			throw badRequest(spellName + " " + level + " picks the town: town=...; " + choices);
		const ObjectInstanceID townID = objectID(params["town"], "town");
		const auto chosen = std::find_if(pool.begin(), pool.end(), [&townID](const CGTownInstance * town) { return town->id == townID; });
		if(chosen == pool.end())
			throw notAllowed("town " + std::to_string(townID.getNum()) + " is not a town of the player's team; " + choices);
		if((*chosen)->getVisitingHero())
			throw notAllowed(objectName(**chosen) + " has a visiting hero; " + choices);
		return (*chosen)->visitablePos();
	}
	const CGTownInstance * nearest = spells::adventure::TownRelatedAdventureSpellEffect::findNearestTown(hero->visitablePos(), pool);
	if(!nearest)
		throw notAllowed("the player's team has no town for " + spellName + " to reach");
	const std::string nearestName = objectName(*nearest);
	if(!params["town"].isNull() && objectID(params["town"], "town") != nearest->id)
		throw notAllowed(spellName + " " + level + " goes to the nearest town only (" + nearestName + "); Advanced lets the hero pick");
	if(nearest->getVisitingHero())
		throw notAllowed(spellName + " " + level + " goes to the nearest town, " + nearestName + ", which has a visiting hero: it would fail");
	return nearest->visitablePos();
}

JsonNode BridgeAI::castSpell(const JsonNode & params)
{
	// Sends CastAdvSpell after the checks the spell book window makes, and those the server makes without telling why.
	const CGHeroInstance * hero = ownHero(params["hero"]);
	const std::string name = heroName(*hero);
	if(!params["spell"].isString())
		throw badRequest("cast_spell needs params.spell, a spell key such as core:dimensionDoor, or its name");
	const CSpell * spell = spellNamed(params["spell"].String());
	if(!spell)
		throw badRequest("no spell " + params["spell"].String() + "; give a key such as core:townPortal, or a spell's name");
	const std::string spellName = spell->getNameTranslated();
	if(!spell->isAdventure())
		throw notAllowed(spellName + " is a battle spell: the battle AI casts it in battles");
	if(!hero->canCastThisSpell(spell))
	{
		std::vector<std::string> castable;
		for(const CSpell * each : LIBRARY->spellh->getObjects())
			if(each && each->isAdventure() && !each->isCreatureAbility() && hero->canCastThisSpell(each))
				castable.push_back(each->getNameTranslated());
		throw notAllowed(name + " cannot cast " + spellName + ": it is in neither the hero's spellbook nor a scroll" + (hero->hasSpellbook() ? "" : " (the hero has no spellbook)")
			+ "; map spells the hero can cast: " + (castable.empty() ? std::string("none") : boost::algorithm::join(castable, ", ")));
	}
	if(hero->isGarrisoned())
		throw notAllowed(name + " is in " + (hero->getVisitedTown() ? objectName(*hero->getVisitedTown()) : std::string("a town")) + "'s garrison: heroes cast map spells outside it (swap_garrison first)");
	const int cost = hero->getSpellCost(spell);
	if(hero->mana < cost)
		throw notAllowed(spellName + " costs " + std::to_string(cost) + " spell points; " + name + " has " + std::to_string(hero->mana));
	const IAdventureSpellMechanics & mechanics = spell->getAdventureMechanics();
	const int limit = mechanics.getCastsLimit(hero, act->getMapSize());
	const int castsBefore = mechanics.getCastsAlreadyPerformed(hero);
	if(limit > 0 && castsBefore >= limit)
		throw notAllowed(name + " has cast " + spellName + " " + std::to_string(castsBefore) + " times today, the most at " + masteryName(hero->getSpellSchoolLevel(spell)) + " level in its school");
	spells::detail::ProblemImpl problem;
	if(!mechanics.canBeCast(problem, act.get(), hero))
		throw notAllowed(problemText(problem, name + " cannot cast " + spellName + " now"));
	if(spellActive(*hero, *spell))
		throw notAllowed(spellName + " is already active on " + name + " today");
	const int3 target = spellTarget(hero, spell, params);

	const ObjectInstanceID heroID = hero->id;
	const std::string nameTextID = hero->getNameTextID();
	const bool moves = mechanics.getEffectAs<DimensionDoorEffect>(hero) || mechanics.getEffectAs<TownPortalEffect>(hero);
	JsonNode result = perform([&]()
	{
		act->castSpell(hero, spell->getId(), target);
	});
	hero = act->getHero(heroID);
	// The cast counter rises when the effect went through (with the mana): mana alone misleads, as a town
	// visited through Town Portal refills it, and a battle after Dimension Door spends it.
	const bool cast = hero ? mechanics.getCastsAlreadyPerformed(hero) > castsBefore : !result.Struct().count("reason");
	result["done"].Bool() = cast;
	if(cast)
		result.Struct().erase("reason");
	else if(!result.Struct().count("reason"))
		result["reason"].String() = "cancelled";

	JsonNode & entry = result["cast"];
	entry["spell"].String() = spell->getJsonKey();
	entry["name"].String() = spellName;
	entry["cost"].Integer() = cost;
	if(limit > 0 && hero)
		entry["casts_left"].Integer() = std::max(0, limit - mechanics.getCastsAlreadyPerformed(hero));
	// Summon Boat and Scuttle Boat can fail their roll, and Dimension Door its landing, with the mana spent.
	if(cast)
	{
		const auto text = [](const std::string & textID, const std::optional<std::string> & name)
		{
			MetaString message = MetaString::createFromTextID(textID);
			if(name)
				message.replaceTextID(*name);
			return boost::algorithm::trim_copy(translated(message));
		};
		const std::vector<std::string> failures = {text("core.genrltxt.336", nameTextID), text("core.genrltxt.337", nameTextID), text("core.genrltxt.70", std::nullopt)};
		for(const JsonNode & window : result["shown"].Vector())
			if(vstd::contains(failures, boost::algorithm::trim_copy(window["text"].String())))
				entry["effect"].String() = "failed";
	}
	if(hero)
		result["mana"].Integer() = hero->mana;

	if(moves)
	{
		result["hero"].Integer() = heroID.getNum();
		if(hero)
		{
			result["position"] = position(hero->visitablePos());
			result["movement"].Integer() = hero->movementPointsRemaining();
			result["threats"] = threats(*act, hero->visitablePos());
		}
		if(cast)
		{
			std::scoped_lock lock(mx);
			if(!hero)
				result["stopped"].String() = "hero_gone";
			else if(!questions.empty())
				result["stopped"].String() = "query";
			else
				result["stopped"].String() = hero->visitablePos() == target ? "arrived" : "blocked";
		}
	}
	{
		// View Air and View Earth: what the world view screen showed, once.
		std::scoped_lock lock(mx);
		if(viewed)
			result["seen"].Vector() = std::move(*viewed);
		viewed.reset();
	}
	return result;
}

JsonNode BridgeAI::cheat(const JsonNode & params)
{
	// Sends the text as chat (PlayerMessage), which the server reads as a cheat code. Probes only.
	if(!cheatsAllowed())
		throw notAllowed("cheats are off (vcmiclient --bridge-cheats)");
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
