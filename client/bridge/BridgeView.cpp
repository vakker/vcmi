/*
 * BridgeView.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "BridgeView.h"

#include "../GameInstance.h"

#include "../../lib/CCreatureHandler.h"
#include "../../lib/CPlayerState.h"
#include "../../lib/CSkillHandler.h"
#include "../../lib/GameLibrary.h"
#include "../../lib/IGameSettings.h"
#include "../../lib/ResourceSet.h"
#include "../../lib/RoadHandler.h"
#include "../../lib/TerrainHandler.h"
#include "../../lib/bonuses/BonusSelector.h"
#include "../../lib/constants/NumericConstants.h"
#include "../../lib/entities/artifact/ArtifactUtils.h"
#include "../../lib/entities/artifact/CArtHandler.h"
#include "../../lib/entities/artifact/CArtifact.h"
#include "../../lib/entities/artifact/CArtifactInstance.h"
#include "../../lib/entities/building/CBuilding.h"
#include "../../lib/entities/faction/CFaction.h"
#include "../../lib/entities/faction/CTown.h"
#include "../../lib/entities/hero/CHero.h"
#include "../../lib/entities/hero/CHeroClass.h"
#include "../../lib/gameState/InfoAboutArmy.h"
#include "../../lib/gameState/UpgradeInfo.h"
#include "../../lib/mapObjects/CGCreature.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/mapObjects/CGTownInstance.h"
#include "../../lib/mapObjects/CRewardableObject.h"
#include "../../lib/mapObjects/IMarket.h"
#include "../../lib/mapObjects/IOwnableObject.h"
#include "../../lib/mapObjects/MiscObjects.h"
#include "../../lib/mapObjects/army/CStackInstance.h"
#include "../../lib/mapping/CMapHeader.h"
#include "../../lib/mapping/TerrainTile.h"
#include "../../lib/networkPacks/TradeItem.h"
#include "../../lib/pathfinder/CGPathNode.h"
#include "../../lib/pathfinder/PathfinderCache.h"
#include "../../lib/pathfinder/PathfinderOptions.h"
#include "../../lib/pathfinder/PathfinderUtil.h"
#include "../../lib/spells/CSpellHandler.h"
#include "../../lib/spells/adventure/AdventureSpellEffect.h"
#include "../../lib/texts/ITranslator.h"
#include "../../lib/texts/MetaString.h"

namespace bridge
{
namespace
{
constexpr int MAX_REACH_TURNS = 7;

// Map and campaign texts resolve only through the client's translator.
std::string translated(const std::string & textID)
{
	return GAME->translator().translate(textID);
}

std::string translated(const MetaString & text)
{
	return text.toString(&GAME->translator());
}

/// Lines of a game text joined on one line with "; ".
std::string oneLine(const std::string & text)
{
	std::vector<std::string> lines;
	boost::algorithm::split(lines, text, boost::is_any_of("\n"));
	for(auto & line : lines)
		boost::algorithm::trim(line);
	std::erase_if(lines, [](const std::string & line) { return line.empty(); });
	return boost::algorithm::join(lines, "; ");
}

JsonNode heroPrimarySkills(const CGHeroInstance & hero)
{
	JsonNode node;
	for(const PrimarySkill & skill : PrimarySkill::ALL_SKILLS())
		node[primarySkillName(skill)].Integer() = hero.getPrimSkillLevel(skill);
	return node;
}

/// The hero slots by name. Not ArtifactPosition::encode: it reads a list kept in another order (spell book first).
const std::map<ArtifactPosition, std::string> & slotNames()
{
	static const std::map<ArtifactPosition, std::string> names = {
		{ArtifactPosition::HEAD, "head"},
		{ArtifactPosition::SHOULDERS, "shoulders"},
		{ArtifactPosition::NECK, "neck"},
		{ArtifactPosition::RIGHT_HAND, "right_hand"},
		{ArtifactPosition::LEFT_HAND, "left_hand"},
		{ArtifactPosition::TORSO, "torso"},
		{ArtifactPosition::RIGHT_RING, "right_ring"},
		{ArtifactPosition::LEFT_RING, "left_ring"},
		{ArtifactPosition::FEET, "feet"},
		{ArtifactPosition::MISC1, "misc1"},
		{ArtifactPosition::MISC2, "misc2"},
		{ArtifactPosition::MISC3, "misc3"},
		{ArtifactPosition::MISC4, "misc4"},
		{ArtifactPosition::MISC5, "misc5"},
		{ArtifactPosition::MACH1, "mach1"},
		{ArtifactPosition::MACH2, "mach2"},
		{ArtifactPosition::MACH3, "mach3"},
		{ArtifactPosition::MACH4, "mach4"},
		{ArtifactPosition::SPELLBOOK, "spellbook"},
	};
	return names;
}

/// An artifact's description without its "{Name}" title line, the spell named for a scroll.
std::string artifactDescription(const CArtifact & type, SpellID scrollSpell = SpellID::NONE)
{
	std::string text = type.getDescriptionTranslated();
	if(type.getId() == ArtifactID::SPELL_SCROLL)
		ArtifactUtils::insertScrrollSpellName(text, scrollSpell);
	boost::algorithm::trim(text);
	if(!text.empty() && text.front() == '{')
	{
		const auto end = text.find('}');
		if(end != std::string::npos && text.find('\n') > end)
			text.erase(0, end + 1);
	}
	boost::algorithm::trim(text);
	return text;
}

JsonNode artifact(const CArtifactInstance & instance)
{
	JsonNode node = artifactType(*instance.getType());
	if(instance.getType()->getId() == ArtifactID::SPELL_SCROLL)
		node["description"].String() = artifactDescription(*instance.getType(), instance.getScrollSpellID());
	return node;
}

/// True when the spell's bonuses are on the hero at his mastery or higher, as
/// AdventureSpellMechanics::bonusesAlreadyActive (private) decides.
bool spellActive(const CGHeroInstance & hero, const CSpell & spell)
{
	const auto mastery = static_cast<MasteryLevel::Type>(hero.getSpellSchoolLevel(&spell));
	const auto selector = Selector::source(BonusSource::SPELL_EFFECT, BonusSourceID(spell.getId())).And(Selector::type()(BonusType::SPELL_CAST_COUNTER).Not());
	return std::ranges::any_of(*hero.getBonuses(selector), [mastery](const auto & bonus)
	{
		const auto level = bonus->sid.template as<SpellWithMasteryID>().getMastery();
		return level != MasteryLevel::ANY && level >= mastery;
	});
}

/// One spell the hero can cast, as his spell book lists it.
JsonNode spellEntry(const CCallback & cb, const CGHeroInstance & hero, const CSpell & spell)
{
	JsonNode entry;
	entry["spell"].String() = spell.getJsonKey();
	entry["name"].String() = spell.getNameTranslated();
	entry["level"].Integer() = spell.getLevel();
	entry["school_level"].Integer() = hero.getSpellSchoolLevel(&spell);
	entry["cost"].Integer() = hero.getSpellCost(&spell);
	entry["adventure"].Bool() = spell.isAdventure();
	if(!spell.isAdventure())
		return entry;
	const IAdventureSpellMechanics & mechanics = spell.getAdventureMechanics();
	const int limit = mechanics.getCastsLimit(&hero, cb.getMapSize());
	if(limit > 0)
		entry["casts_left"].Integer() = std::max(0, limit - mechanics.getCastsAlreadyPerformed(&hero));
	// The spell book window selects a target tile for these effects.
	if(const auto * ranged = mechanics.getEffectAs<AdventureSpellRangedEffect>(&hero))
	{
		entry["target"].String() = "tile";
		entry["range"]["x"].Integer() = ranged->getRangeX();
		entry["range"]["y"].Integer() = ranged->getRangeY();
	}
	else
		entry["target"].String() = "none";
	entry["active"].Bool() = spellActive(hero, spell);
	return entry;
}

JsonNode hero(const CCallback & cb, const CGHeroInstance & hero)
{
	JsonNode node;
	node["id"].Integer() = hero.id.getNum();
	node["name"].String() = translated(hero.getNameTextID());
	node["hero"].String() = hero.getHeroTypeID().toHeroType()->getJsonKey();
	node["class"].String() = hero.getHeroClass()->getJsonKey();
	node["position"] = position(hero.visitablePos());
	node["level"].Integer() = hero.level;
	node["experience"].Integer() = hero.exp;
	node["mana"].Integer() = hero.mana;
	node["mana_max"].Integer() = hero.manaLimit();
	node["movement"].Integer() = hero.movementPointsRemaining();
	node["movement_max"].Integer() = hero.movementPointsLimit();
	node["primary"] = heroPrimarySkills(hero);

	JsonVector & secondary = node["secondary"].Vector();
	for(const auto & [skill, level] : hero.secSkills)
	{
		if(skill == SecondarySkill::NONE)
			continue;
		JsonNode entry;
		entry["skill"].String() = skill.toSkill()->getJsonKey();
		entry["name"].String() = skill.toSkill()->getNameTranslated();
		entry["level"].Integer() = level;
		secondary.push_back(entry);
	}

	JsonVector & worn = node["artifacts"].Vector();
	for(const auto & [slot, info] : hero.artifactsWorn)
	{
		const CArtifactInstance * instance = info.getArt();
		if(!instance || info.locked)
			continue;
		JsonNode entry = artifact(*instance);
		entry["slot"].String() = slotName(slot);
		worn.push_back(entry);
	}

	JsonVector & backpack = node["backpack"].Vector();
	for(std::size_t index = 0; index < hero.artifactsInBackpack.size(); ++index)
	{
		if(const CArtifactInstance * instance = hero.artifactsInBackpack[index].getArt())
		{
			JsonNode entry = artifact(*instance);
			entry["index"].Integer() = static_cast<si64>(index);
			backpack.push_back(entry);
		}
	}

	// The spell book window lists the book's spells and those of scrolls and other artifacts.
	node["spellbook"].Bool() = hero.hasSpellbook();
	JsonVector & spells = node["spells"].Vector();
	for(const CSpell * spell : LIBRARY->spellh->getObjects())
		if(spell && !spell->isCreatureAbility() && hero.canCastThisSpell(spell))
			spells.push_back(spellEntry(cb, hero, *spell));

	if(const CGTownInstance * town = hero.getVisitedTown())
		node["town"].Integer() = town->id.getNum();
	node["in_boat"].Bool() = hero.inBoat();
	node["army"] = armyWithUpgrades(cb, hero);
	return node;
}

std::string buildModeName(CBuilding::EBuildMode mode)
{
	for(const auto & [name, each] : CBuilding::MODES)
		if(each == mode)
			return name;
	throw std::runtime_error("unknown building mode " + std::to_string(static_cast<int>(mode)));
}

std::string buildingStateName(EBuildingState state)
{
	switch(state)
	{
		case EBuildingState::HAVE_CAPITAL: return "have_capital";
		case EBuildingState::NO_WATER: return "no_water";
		case EBuildingState::FORBIDDEN: return "forbidden";
		case EBuildingState::ADD_MAGES_GUILD: return "add_mages_guild";
		case EBuildingState::ALREADY_PRESENT: return "already_present";
		case EBuildingState::CANT_BUILD_TODAY: return "cant_build_today";
		case EBuildingState::NO_RESOURCES: return "no_resources";
		case EBuildingState::ALLOWED: return "allowed";
		case EBuildingState::PREREQUIRES: return "prerequires";
		case EBuildingState::MISSING_BASE: return "missing_base";
		case EBuildingState::BUILDING_ERROR: return "building_error";
		case EBuildingState::TOWN_NOT_OWNED: return "town_not_owned";
	}
	throw std::runtime_error("unknown building state " + std::to_string(static_cast<int>(state)));
}

/// Every building of the town's faction that the town has not built, with its state as the town hall shows it.
JsonNode unbuilt(const CCallback & cb, const CGTownInstance & town)
{
	JsonNode list;
	list.Vector();
	for(const auto & [id, building] : town.getTown()->buildings)
	{
		if(town.hasBuilt(id))
			continue;
		const EBuildingState state = cb.canBuildStructure(&town, id);
		JsonNode entry;
		entry["building"].String() = buildingKey(*building);
		entry["name"].String() = building->getNameTranslated();
		entry["mode"].String() = buildModeName(building->mode);
		entry["state"].String() = buildingStateName(state);
		entry["cost"] = cost(building->resources);
		const std::string description = building->getDescriptionTranslated();
		if(!description.empty())
			entry["description"].String() = description;
		if(state == EBuildingState::PREREQUIRES || state == EBuildingState::MISSING_BASE)
		{
			// The town hall's text: the requirements not built yet, or the building an upgrade needs.
			const std::string needs = state == EBuildingState::MISSING_BASE
				? town.getTown()->buildings.at(building->upgrade)->getNameTranslated()
				: town.genBuildingRequirements(id).toString([&town](const BuildingID & each) { return town.getTown()->buildings.at(each)->getNameTranslated(); });
			entry["needs"].String() = oneLine(needs);
		}
		if(id.isDwelling())
		{
			const auto level = static_cast<std::size_t>(BuildingID::getLevelIndexFromDwelling(id));
			const auto upgrade = static_cast<std::size_t>(BuildingID::getUpgradeNoFromDwelling(id));
			const auto & tiers = town.getTown()->creatures;
			if(level < tiers.size() && upgrade < tiers[level].size())
			{
				const CCreature * creature = tiers[level][upgrade].toCreature();
				JsonNode & dwelling = entry["dwelling"];
				dwelling["creature"].String() = creature->getJsonKey();
				dwelling["name"].String() = creature->getNamePluralTranslated();
				dwelling["level"].Integer() = static_cast<int>(level) + 1;
			}
		}
		list.Vector().push_back(entry);
	}
	return list;
}

JsonNode town(const CCallback & cb, const CGTownInstance & town)
{
	JsonNode node;
	node["id"].Integer() = town.id.getNum();
	node["name"].String() = translated(town.getNameTextID());
	node["faction"].String() = town.getFaction()->getJsonKey();
	node["position"] = position(town.visitablePos());
	node["hall_level"].Integer() = town.hallLevel();
	node["fort_level"].Integer() = town.fortLevel();
	node["mage_guild_level"].Integer() = town.mageGuildLevel();
	node["built_today"].Bool() = town.built > 0;

	JsonVector & buildings = node["buildings"].Vector();
	for(const BuildingID & id : town.getBuildings())
	{
		const auto & all = town.getTown()->buildings;
		auto found = all.find(id);
		if(found == all.end())
			continue;
		JsonNode entry;
		entry["building"].String() = buildingKey(*found->second);
		entry["name"].String() = found->second->getNameTranslated();
		buildings.push_back(entry);
	}
	node["unbuilt"] = unbuilt(cb, town);

	// Each level's list holds what its dwellings offer, the base creature first; they share one stock.
	JsonVector & recruits = node["recruits"].Vector();
	for(std::size_t level = 0; level < town.creatures.size(); ++level)
	{
		const auto & [available, creatures] = town.creatures[level];
		for(const CreatureID & id : creatures)
		{
			const CCreature * creature = id.toCreature();
			JsonNode entry;
			entry["level"].Integer() = static_cast<int>(level) + 1;
			entry["creature"].String() = creature->getJsonKey();
			entry["name"].String() = creature->getNamePluralTranslated();
			entry["singular"].String() = creature->getNameSingularTranslated();
			entry["available"].Integer() = available;
			entry["cost"] = cost(creature->getFullRecruitCost());
			recruits.push_back(entry);
		}
	}

	node["income"] = resourceAmounts(town.dailyIncome());
	if(const CGHeroInstance * hero = town.getGarrisonHero())
		node["garrison_hero"].Integer() = hero->id.getNum();
	if(const CGHeroInstance * hero = town.getVisitingHero())
		node["visiting_hero"].Integer() = hero->id.getNum();
	node["army"] = armyWithUpgrades(cb, town);

	// The war machines the blacksmith (or another building) sells to a hero in the town.
	JsonVector & blacksmith = node["blacksmith"].Vector();
	for(const CArtifact * each : LIBRARY->arth->getObjects())
	{
		if(!each || each->getWarMachine() == CreatureID::NONE || !town.isWarMachineAvailable(each->getId()))
			continue;
		JsonNode entry = artifactType(*each);
		entry["cost"]["gold"].Integer() = each->getPrice();
		blacksmith.push_back(entry);
	}

	// The town window opens the Artifact Merchant only with a hero in the town.
	if(town.allowsTrade(EMarketMode::RESOURCE_ARTIFACT))
	{
		if(town.getVisitingHero() || town.getGarrisonHero())
			node["merchant"]["goods"] = artifactGoods(town);
		else
			node["merchant"]["needs_hero"].Bool() = true;
	}
	return node;
}

int intParam(const JsonNode & params, const std::string & key, int fallback)
{
	const JsonNode & value = params[key];
	if(value.isNull())
		return fallback;
	if(!value.isNumber())
		throw RequestError{"bad_request", key + " must be a number"};
	return static_cast<int>(value.Integer());
}

/// The player's hero that params.hero names. Throws RequestError when it names none.
const CGHeroInstance * ownHero(const CCallback & cb, const JsonNode & params)
{
	if(!params["hero"].isNumber())
		throw RequestError{"bad_request", "hero must be a hero id"};
	const ObjectInstanceID heroID(static_cast<int32_t>(params["hero"].Integer()));
	for(const CGHeroInstance * each : cb.getHeroesInfo())
		if(each->id == heroID)
			return each;
	throw RequestError{"bad_hero", "no hero " + std::to_string(heroID.getNum()) + " of this player"};
}

/// What a hero does on stepping onto a path node.
std::string actionName(EPathNodeAction action)
{
	switch(action)
	{
		case EPathNodeAction::VISIT:
		case EPathNodeAction::BLOCKING_VISIT:
		case EPathNodeAction::TELEPORT_BLOCKING_VISIT:
			return "visit";
		case EPathNodeAction::BATTLE:
		case EPathNodeAction::TELEPORT_BATTLE:
			return "fight";
		case EPathNodeAction::EMBARK:
			return "embark";
		case EPathNodeAction::DISEMBARK:
			return "disembark";
		default:
			return "normal";
	}
}

/// How a hero on land may enter an explored tile, by the pathfinder's rule and the player's team's fog of war.
EPathAccessibility landAccess(const CCallback & cb, const int3 & tile)
{
	const TeamState * team = cb.getPlayerTeam(*cb.getPlayerID());
	if(!team)
		throw std::runtime_error("no team for player " + cb.getPlayerID()->toString());
	return PathfinderUtil::evaluateAccessibility<EPathfindingLayer::LAND>(tile, *cb.getTile(tile), team->fogOfWarMap, *cb.getPlayerID(), cb);
}

char accessLetter(EPathAccessibility access)
{
	switch(access)
	{
		case EPathAccessibility::ACCESSIBLE: return 'a';
		case EPathAccessibility::VISITABLE: return 'v';
		case EPathAccessibility::BLOCKVIS: return 'b';
		case EPathAccessibility::GUARDED: return 'g';
		default: return 'x';
	}
}

/// One character per terrain index: 'a' to 'z', then 'A' to 'Z'; '*' past that.
char terrainLetter(const TerrainId & terrain)
{
	const int index = terrain.getNum();
	if(index >= 0 && index < 26)
		return static_cast<char>('a' + index);
	if(index >= 26 && index < 52)
		return static_cast<char>('A' + index - 26);
	return '*';
}

/// One digit per road index, 1 to 9; '*' past that.
char roadLetter(const RoadId & road)
{
	const int index = road.getNum();
	return index >= 1 && index <= 9 ? static_cast<char>('0' + index) : '*';
}

/// The army of another player's hero or town as the game shows it: exact counts, quantity ranges, or nothing for a
/// count hidden by Disguise.
void seenArmy(JsonNode & node, const ArmyDescriptor & seen)
{
	JsonVector & stacks = node["army"].Vector();
	bool hidden = false;
	for(const auto & [slot, stack] : seen)
	{
		const CCreature * creature = stack.getCreature();
		if(!creature)
			continue;
		JsonNode entry;
		entry["slot"].Integer() = slot.getNum();
		entry["creature"].String() = creature->getJsonKey();
		entry["name"].String() = creature->getNamePluralTranslated();
		if(seen.isDetailed && stack.getCount() > 0)
			entry["count"].Integer() = stack.getCount();
		else if(!seen.isDetailed)
		{
			// A rough count holds the quantity id; 0 means unknown.
			const auto quantity = static_cast<CCreature::CreatureQuantityId>(stack.getCount());
			if(quantity >= CCreature::CreatureQuantityId::FEW && quantity <= CCreature::CreatureQuantityId::LEGION)
				entry["quantity"].String() = CCreature::getQuantityRangeStringForId(quantity);
			else
				hidden = true;
		}
		else
			hidden = true;
		stacks.push_back(entry);
	}
	if(hidden)
		node["counts_hidden"].Bool() = true;
}

/// A hero of another player whose own tile is unexplored. The map draws the explored part of his sprite (class and
/// flag), but hover and right-click need his tile explored, so his name, identity and army stay unknown.
bool partlySeen(const CCallback & cb, const CGHeroInstance & hero)
{
	return hero.ID == Obj::HERO && hero.getOwner() != *cb.getPlayerID() && !cb.isVisible(hero.visitablePos());
}

void partlySeenHero(JsonNode & node, const CGHeroInstance & hero)
{
	node["type"].String() = hero.getTypeName();
	node["name"].String() = hero.getHeroClass()->getNameTranslated() + "-class hero";
	node["class"].String() = hero.getHeroClass()->getJsonKey();
	node["position"] = position(hero.visitablePos());
	if(hero.getOwner().isValidPlayer())
		node["owner"].String() = hero.getOwner().toString();
	node["seen"].String() = "partly";
}

/// The player's hero whose Visions show `target` in detail, as the right-click popup does with that hero selected.
const CGHeroInstance * visionsViewer(const CCallback & cb, const CGObjectInstance & target, BonusSubtypeID subtype)
{
	for(const CGHeroInstance * each : cb.getHeroesInfo())
		if(each->hasVisions(&target, subtype))
			return each;
	return nullptr;
}

/// Another player's hero as the player sees him: class and army as the game shows them, and under Visions his
/// skills. False when the game gives nothing; throws std::runtime_error for a hero out of sight.
bool seenHero(const CCallback & cb, const CGHeroInstance & hero, JsonNode & node)
{
	const PlayerColor player = *cb.getPlayerID();
	const bool enemy = cb.getPlayerRelations(player, hero.getOwner()) == PlayerRelations::ENEMIES;
	const CGHeroInstance * viewer = enemy ? visionsViewer(cb, hero, BonusCustomSubtype::visionsHeroes) : nullptr;
	InfoAboutHero info;
	if(!cb.getHeroInfo(&hero, info, viewer))
		return false;
	seenArmy(node, info.army);
	if(info.hclass)
		node["class"].String() = info.hclass->getJsonKey();
	if(viewer && info.details)
	{
		node["details"].String() = "visions";
		node["primary"] = primarySkills(info.details->primskills);
		node["mana"].Integer() = info.details->mana;
		if(info.details->manaLimit >= 0)
			node["mana_max"].Integer() = info.details->manaLimit;
		node["morale"].Integer() = info.details->morale;
		node["luck"].Integer() = info.details->luck;
	}
	return true;
}

/// A mine's guards as its hover text shows them: a quantity range per stack.
void mineGuards(JsonNode & node, const CGMine & mine)
{
	if(mine.stacksCount() == 0)
		return;
	JsonVector & guards = node["guards"].Vector();
	for(const auto & [slot, stack] : mine.Slots())
	{
		const CCreature * creature = stack->getCreature();
		JsonNode entry;
		entry["creature"].String() = creature->getJsonKey();
		entry["name"].String() = creature->getNamePluralTranslated();
		entry["quantity"].String() = CCreature::getQuantityRangeStringForId(stack->getQuantityID());
		guards.push_back(entry);
	}
}

/// A guarded reward object's guards as its popup shows them: exact counts per creature, once the player's team has
/// scouted it and the game setting shows them.
void bankGuards(const CCallback & cb, JsonNode & node, const CRewardableObject & bank)
{
	if(bank.stacksCount() == 0 || !bank.wasScouted(*cb.getPlayerID()) || !cb.getSettings().getBoolean(EGameSettings::BANKS_SHOW_GUARDS_COMPOSITION))
		return;
	std::map<CreatureID, int> counts;
	for(const auto & [slot, stack] : bank.Slots())
		counts[stack->getCreatureID()] += stack->getCount();
	JsonVector & guards = node["guards"].Vector();
	for(const auto & [creatureID, count] : counts)
	{
		const CCreature * creature = creatureID.toCreature();
		JsonNode entry;
		entry["creature"].String() = creature->getJsonKey();
		entry["name"].String() = creature->getNamePluralTranslated();
		entry["count"].Integer() = count;
		guards.push_back(entry);
	}
}

/// The gold a market asks for an artifact, as its window computes it; nothing when it does not sell it.
std::optional<int> artifactPrice(const IMarket & market, const ArtifactID & artifact)
{
	int gold = 0;
	int count = 0;
	if(!market.getOffer(GameResID::GOLD, artifact.getNum(), gold, count, EMarketMode::RESOURCE_ARTIFACT) || count < 1)
		return std::nullopt;
	return gold;
}

JsonNode date(const CCallback & cb)
{
	const Calendar calendar = cb.getCalendar();
	JsonNode node;
	node["day"].Integer() = calendar.getCurrentDay();
	node["day_of_week"].Integer() = calendar.getDayOfWeek();
	node["week"].Integer() = calendar.getWeek();
	node["month"].Integer() = calendar.getMonth();
	return node;
}

/// What the scenario window shows every player: the map's name and story, and how to win and lose.
JsonNode scenario(const CCallback & cb)
{
	JsonNode node;
	node.Struct();
	if(const CMapHeader * header = cb.getMapHeader())
	{
		node["name"].String() = translated(header->name);
		node["description"].String() = translated(header->description);
		node["victory"].String() = translated(header->victoryMessage);
		node["loss"].String() = translated(header->defeatMessage);
	}
	return node;
}

/// True when a walk that ends at the node stops on the tile before it: the object there is visited or fought from
/// beside it. A hero visiting a town stands in its gate.
bool endsBeside(const CCallback & cb, const CGPathNode & last)
{
	switch(last.action)
	{
		case EPathNodeAction::BLOCKING_VISIT:
		case EPathNodeAction::TELEPORT_BLOCKING_VISIT:
			return true;
		case EPathNodeAction::BATTLE:
		case EPathNodeAction::TELEPORT_BATTLE:
			return landAccess(cb, last.coord) == EPathAccessibility::BLOCKVIS;
		default:
			return false;
	}
}
}

JsonNode resourceAmounts(const ResourceSet & amounts)
{
	JsonNode node;
	node.Struct();
	// The seven standard resources always appear; resources added by mods only when held.
	for(int index = GameResID::WOOD; index < GameResID::COUNT; ++index)
		node[GameResID::encode(index)].Integer() = amounts[GameResID(index)];
	for(const auto & [resource, amount] : amounts)
		node[GameResID::encode(resource.getNum())].Integer() = amount;
	return node;
}

std::string slotName(const ArtifactPosition & slot)
{
	if(ArtifactUtils::isSlotBackpack(slot))
		return "backpack:" + std::to_string(slot.getNum() - ArtifactPosition::BACKPACK_START);
	auto found = slotNames().find(slot);
	return found != slotNames().end() ? found->second : "slot" + std::to_string(slot.getNum());
}

JsonNode artifactType(const CArtifact & type)
{
	JsonNode node;
	node["artifact"].String() = type.getJsonKey();
	node["name"].String() = type.getNameTranslated();
	JsonVector & slots = node["slots"].Vector();
	const auto & possible = type.getPossibleSlots();
	if(const auto onHero = possible.find(ArtBearer::HERO); onHero != possible.end())
		for(const ArtifactPosition & slot : onHero->second)
			slots.push_back(JsonNode(slotName(slot)));
	const std::string text = artifactDescription(type);
	if(!text.empty())
		node["description"].String() = text;
	return node;
}

JsonNode artifactGoods(const IMarket & market)
{
	JsonNode goods;
	goods.Vector();
	for(const TradeItemBuy & item : market.availableItemsIds(EMarketMode::RESOURCE_ARTIFACT))
	{
		// A sold-out place holds ArtifactID::NONE.
		const ArtifactID id = item.as<ArtifactID>();
		const CArtifact * type = id.hasValue() ? id.toArtifact() : nullptr;
		const std::optional<int> price = type ? artifactPrice(market, id) : std::nullopt;
		if(!price)
			continue;
		JsonNode entry = artifactType(*type);
		entry["cost"]["gold"].Integer() = *price;
		goods.Vector().push_back(entry);
	}
	return goods;
}

JsonNode cost(const ResourceSet & amounts)
{
	JsonNode node;
	node.Struct();
	for(const auto & [resource, amount] : amounts)
		if(amount != 0)
			node[GameResID::encode(resource.getNum())].Integer() = amount;
	return node;
}

JsonNode marketRates(const IMarket & market)
{
	JsonNode rates;
	JsonVector & list = rates.Vector();
	for(int give = GameResID::WOOD; give < GameResID::COUNT; ++give)
	{
		for(int take = GameResID::WOOD; take < GameResID::COUNT; ++take)
		{
			int giveLot = 0;
			int getLot = 0;
			if(give == take || !market.getOffer(give, take, giveLot, getLot, EMarketMode::RESOURCE_RESOURCE) || giveLot < 1)
				continue;
			JsonNode entry;
			entry["give"].String() = GameResID::encode(give);
			entry["take"].String() = GameResID::encode(take);
			entry["give_lot"].Integer() = giveLot;
			entry["get_lot"].Integer() = getLot;
			list.push_back(entry);
		}
	}
	return rates;
}

JsonNode position(const int3 & pos)
{
	JsonNode node;
	node["x"].Integer() = pos.x;
	node["y"].Integer() = pos.y;
	node["z"].Integer() = pos.z;
	return node;
}

std::string buildingKey(const CBuilding & building)
{
	// Every faction has its own mageGuild1, so the building's own key does not name one building.
	const std::string own = building.getJsonKey();
	return building.getUniqueTypeID().getFaction().toFaction()->getJsonKey() + '.' + own.substr(own.find(':') + 1);
}

int3 parsePosition(const JsonNode & node, const std::string & name)
{
	if(!node.isStruct() || !node["x"].isNumber() || !node["y"].isNumber() || !node["z"].isNumber())
		throw RequestError{"bad_request", name + " must be a position {x, y, z}"};
	return int3(static_cast<int>(node["x"].Integer()), static_cast<int>(node["y"].Integer()), static_cast<int>(node["z"].Integer()));
}

std::string colorName(const PlayerColor & color)
{
	return color.isValidPlayer() ? color.toString() : "neutral";
}

JsonNode primarySkills(const std::vector<si32> & levels)
{
	JsonNode node;
	for(const PrimarySkill & skill : PrimarySkill::ALL_SKILLS())
		if(skill.getNum() < static_cast<int>(levels.size()))
			node[primarySkillName(skill)].Integer() = levels.at(skill.getNum());
	return node;
}

std::string primarySkillName(const PrimarySkill & skill)
{
	if(skill == PrimarySkill::ATTACK)
		return "attack";
	if(skill == PrimarySkill::DEFENSE)
		return "defense";
	if(skill == PrimarySkill::SPELL_POWER)
		return "spell_power";
	if(skill == PrimarySkill::KNOWLEDGE)
		return "knowledge";
	return "other";
}

JsonNode army(const CCreatureSet & creatures)
{
	JsonNode node;
	JsonVector & stacks = node.Vector();
	for(const auto & [slot, stack] : creatures.Slots())
	{
		const CCreature * creature = stack->getCreature();
		JsonNode entry;
		entry["slot"].Integer() = slot.getNum();
		entry["creature"].String() = creature->getJsonKey();
		entry["name"].String() = creature->getNamePluralTranslated();
		entry["count"].Integer() = stack->getCount();
		stacks.push_back(entry);
	}
	return node;
}

JsonNode armyWithUpgrades(const CCallback & cb, const CArmedInstance & armed)
{
	JsonNode node = army(armed);
	for(JsonNode & entry : node.Vector())
	{
		const SlotID slot(static_cast<int32_t>(entry["slot"].Integer()));
		UpgradeInfo info(armed.getCreature(slot)->getId());
		cb.fillUpgradeInfo(&armed, slot, info);
		const auto & upgrades = info.getAvailableUpgrades();
		const auto & costs = info.getAvailableUpgradeCosts();
		for(std::size_t each = 0; each < upgrades.size() && each < costs.size(); ++each)
		{
			JsonNode upgrade;
			upgrade["creature"].String() = upgrades[each].toCreature()->getJsonKey();
			upgrade["cost"] = cost(costs[each]);
			entry["upgrades"].Vector().push_back(upgrade);
		}
	}
	return node;
}

JsonNode mapObject(const CCallback & cb, const CGObjectInstance & object)
{
	JsonNode node;
	const auto * hero = dynamic_cast<const CGHeroInstance *>(&object);
	// No hover text, id, hero key or subtype for him: each would name the hero.
	if(hero && partlySeen(cb, *hero))
	{
		partlySeenHero(node, *hero);
		return node;
	}
	node["id"].Integer() = object.id.getNum();
	node["type"].String() = object.getTypeName();
	// A prison's subtype is the hero inside, which its popup does not show.
	if(object.ID != Obj::PRISON)
		node["subtype"].String() = object.getSubtypeName();
	node["name"].String() = oneLine(translated(object.getHoverText(*cb.getPlayerID())));
	node["position"] = position(object.visitablePos());
	if(object.getOwner().isValidPlayer())
		node["owner"].String() = object.getOwner().toString();

	const bool foreign = object.getOwner() != *cb.getPlayerID();
	if(const auto * monster = dynamic_cast<const CGCreature *>(&object))
	{
		node["creature"].String() = monster->getCreature()->getJsonKey();
		if(!monster->Slots().empty())
		{
			const CStackInstance & stack = *monster->Slots().begin()->second;
			// Under Visions the hover text gives the exact count.
			if(const CGHeroInstance * viewer = visionsViewer(cb, *monster, BonusCustomSubtype::visionsMonsters))
			{
				node["name"].String() = oneLine(translated(monster->getHoverText(viewer)));
				node["count"].Integer() = stack.getCount();
				node["details"].String() = "visions";
			}
			else
				node["quantity"].String() = CCreature::getQuantityRangeStringForId(stack.getQuantityID());
		}
	}
	else if(hero)
	{
		if(hero->ID == Obj::HERO)
			node["hero"].String() = hero->getHeroTypeID().toHeroType()->getJsonKey();
		if(foreign && hero->ID == Obj::HERO)
		{
			try
			{
				seenHero(cb, *hero, node);
			}
			catch(const std::runtime_error & e) // getHeroInfo throws for a hero whose tile the player has not explored
			{
				logGlobal->warn("Bridge: no info on hero %d at %s: %s", hero->id.getNum(), hero->visitablePos().toString(), e.what());
			}
		}
	}
	else if(const auto * town = dynamic_cast<const CGTownInstance *>(&object))
	{
		node["faction"].String() = town->getFaction()->getJsonKey();
		InfoAboutTown info;
		if(foreign && cb.getTownInfo(town, info))
		{
			seenArmy(node, info.army);
			node["fort_level"].Integer() = info.fortLevel;
		}
	}
	else if(const auto * market = dynamic_cast<const IMarket *>(&object); market && market->allowsTrade(EMarketMode::RESOURCE_ARTIFACT))
	{
		// A Black Market's popup lists its goods, without prices, once the player's team has scouted it.
		const TeamState * team = cb.getPlayerTeam(*cb.getPlayerID());
		if(team && team->scoutedObjects.count(object.id))
		{
			JsonVector & goods = node["goods"].Vector();
			// Kept in a local: a range-for over a temporary's Vector() reads freed memory.
			const JsonNode offered = artifactGoods(*market);
			for(const JsonNode & each : offered.Vector())
			{
				JsonNode entry;
				entry["artifact"] = each["artifact"];
				entry["name"] = each["name"];
				goods.push_back(entry);
			}
		}
		else
			node["goods_known"].Bool() = false;
	}
	else if(const auto * mine = dynamic_cast<const CGMine *>(&object))
		mineGuards(node, *mine);
	else if(const auto * bank = dynamic_cast<const CRewardableObject *>(&object))
		bankGuards(cb, node, *bank);
	return node;
}

JsonNode snapshot(const CCallback & cb)
{
	const PlayerColor color = *cb.getPlayerID();
	JsonNode node;
	node["color"].String() = color.toString();
	node["date"] = date(cb);
	node["scenario"] = scenario(cb);
	node["making_turn"].Bool() = cb.isPlayerMakingTurn(color);
	node["resources"] = resourceAmounts(cb.getResourceAmount());

	// The kingdom window's income: what the player's towns, mines and heroes give each day.
	ResourceSet income;
	JsonVector & owned = node["owned"].Vector();
	for(const CGObjectInstance * object : cb.getPlayerState(color)->getOwnedObjects())
	{
		if(const IOwnableObject * ownable = object->asOwnable())
			income += ownable->dailyIncome();
		if(dynamic_cast<const CGHeroInstance *>(object) || dynamic_cast<const CGTownInstance *>(object))
			continue;
		owned.push_back(mapObject(cb, *object));
	}
	node["income"] = resourceAmounts(income);

	JsonVector & heroes = node["heroes"].Vector();
	for(const CGHeroInstance * each : cb.getHeroesInfo())
		heroes.push_back(hero(cb, *each));

	JsonVector & towns = node["towns"].Vector();
	const CGTownInstance * withTavern = nullptr;
	for(const CGTownInstance * each : cb.getTownsInfo())
	{
		towns.push_back(town(cb, *each));
		if(!withTavern && each->hasBuilt(BuildingID::TAVERN))
			withTavern = each;
	}

	// Every town marketplace of a player trades at the same rates, set by how many it owns.
	for(const CGTownInstance * each : cb.getTownsInfo())
	{
		if(each->allowsTrade(EMarketMode::RESOURCE_RESOURCE))
		{
			node["market"]["rates"] = marketRates(*each);
			break;
		}
	}

	// The heroes for hire are the player's, the same in every tavern.
	JsonVector & tavern = node["tavern"].Vector();
	if(withTavern)
	{
		for(const CGHeroInstance * each : cb.getAvailableHeroes(withTavern))
		{
			JsonNode entry;
			entry["id"].Integer() = each->id.getNum();
			entry["name"].String() = translated(each->getNameTextID());
			entry["hero"].String() = each->getHeroTypeID().toHeroType()->getJsonKey();
			entry["class"].String() = each->getHeroClass()->getJsonKey();
			entry["level"].Integer() = each->level;
			entry["army"] = army(*each);
			tavern.push_back(entry);
		}
	}
	return node;
}

JsonNode rules(const CCallback & cb)
{
	JsonNode node;

	JsonVector & creatures = node["creatures"].Vector();
	for(const CCreature * creature : LIBRARY->creh->getObjects())
	{
		if(!creature)
			continue;
		JsonNode entry;
		entry["creature"].String() = creature->getJsonKey();
		entry["name"].String() = creature->getNamePluralTranslated();
		entry["singular"].String() = creature->getNameSingularTranslated();
		entry["level"].Integer() = creature->getLevel();
		if(creature->getFactionID().hasValue())
			entry["faction"].String() = creature->getFactionID().toFaction()->getJsonKey();
		entry["ai_value"].Integer() = creature->getAIValue();
		entry["speed"].Integer() = creature->getMovementRange();
		JsonVector & upgrades = entry["upgrades"].Vector();
		for(const CreatureID & upgrade : creature->upgrades)
			upgrades.push_back(JsonNode(upgrade.toCreature()->getJsonKey()));
		creatures.push_back(entry);
	}

	JsonVector & terrains = node["terrains"].Vector();
	for(const TerrainType * terrain : LIBRARY->terrainTypeHandler->getObjects())
	{
		if(!terrain)
			continue;
		JsonNode entry;
		entry["terrain"].String() = terrain->getJsonKey();
		entry["name"].String() = terrain->getNameTranslated();
		entry["move_cost"].Integer() = terrain->moveCost;
		entry["passable"].Bool() = terrain->isPassable();
		entry["water"].Bool() = terrain->isWater();
		terrains.push_back(entry);
	}

	JsonVector & roads = node["roads"].Vector();
	for(const RoadType * road : LIBRARY->roadTypeHandler->getObjects())
	{
		if(!road || road->getId() == RoadId::NO_ROAD)
			continue;
		JsonNode entry;
		entry["road"].String() = road->getJsonKey();
		entry["name"].String() = road->getNameTranslated();
		entry["move_cost"].Integer() = road->movementCost;
		roads.push_back(entry);
	}

	const IGameSettings & settings = cb.getSettings();
	JsonNode & movement = node["movement"];
	movement["cost_base"].Integer() = settings.getInteger(EGameSettings::HEROES_MOVEMENT_COST_BASE);
	movement["points_land"] = settings.getValue(EGameSettings::HEROES_MOVEMENT_POINTS_LAND);
	movement["points_sea"] = settings.getValue(EGameSettings::HEROES_MOVEMENT_POINTS_SEA);

	JsonNode & heroes = node["heroes"];
	heroes["cost"]["gold"].Integer() = GameConstants::HERO_GOLD_COST;
	heroes["on_map_cap"].Integer() = settings.getInteger(EGameSettings::HEROES_PER_PLAYER_ON_MAP_CAP);
	heroes["total_cap"].Integer() = settings.getInteger(EGameSettings::HEROES_PER_PLAYER_TOTAL_CAP);
	return node;
}

JsonNode mapArea(const CCallback & cb, const JsonNode & params)
{
	const int3 size = cb.getMapSize();
	const int z = intParam(params, "z", 0);
	if(z < 0 || z >= size.z)
		throw RequestError{"bad_request", "z must be from 0 to " + std::to_string(size.z - 1)};
	const int x = intParam(params, "x", 0);
	const int y = intParam(params, "y", 0);
	const int width = intParam(params, "width", size.x - x);
	const int height = intParam(params, "height", size.y - y);
	if(width < 1 || height < 1)
		throw RequestError{"bad_request", "width and height must be at least 1"};
	// The area clipped to the map.
	const int x0 = std::max(x, 0);
	const int y0 = std::max(y, 0);
	const int x1 = std::min(x + width, size.x);
	const int y1 = std::min(y + height, size.y);
	if(x0 >= x1 || y0 >= y1)
		throw RequestError{"bad_request", "the area is outside the map"};

	JsonNode node;
	node["size"]["width"].Integer() = size.x;
	node["size"]["height"].Integer() = size.y;
	node["size"]["levels"].Integer() = size.z;
	node["area"]["x"].Integer() = x0;
	node["area"]["y"].Integer() = y0;
	node["area"]["z"].Integer() = z;
	node["area"]["width"].Integer() = x1 - x0;
	node["area"]["height"].Integer() = y1 - y0;

	JsonNode & terrainLegend = node["legend"]["terrain"];
	JsonNode & roadLegend = node["legend"]["road"];
	terrainLegend.Struct();
	roadLegend.Struct();
	JsonVector & terrainRows = node["terrain"].Vector();
	JsonVector & roadRows = node["road"].Vector();
	JsonVector & accessRows = node["access"].Vector();
	for(int row = y0; row < y1; ++row)
	{
		std::string terrains;
		std::string roads;
		std::string access;
		for(int column = x0; column < x1; ++column)
		{
			const int3 tilePos(column, row, z);
			if(!cb.isVisible(tilePos))
			{
				terrains += '?';
				roads += '?';
				access += '?';
				continue;
			}
			const TerrainTile * tile = cb.getTile(tilePos);
			const char terrain = terrainLetter(tile->getTerrainID());
			if(terrain != '*')
				terrainLegend[std::string(1, terrain)].String() = tile->getTerrain()->getJsonKey();
			terrains += terrain;
			if(tile->hasRoad())
			{
				const char road = roadLetter(tile->getRoadID());
				if(road != '*')
					roadLegend[std::string(1, road)].String() = tile->getRoad()->getJsonKey();
				roads += road;
			}
			else
				roads += '.';
			access += accessLetter(landAccess(cb, tilePos));
		}
		terrainRows.push_back(JsonNode(terrains));
		roadRows.push_back(JsonNode(roads));
		accessRows.push_back(JsonNode(access));
	}

	JsonVector & objects = node["objects"].Vector();
	for(const CGObjectInstance * object : cb.getAllVisitableObjs())
	{
		const int3 at = object->visitablePos();
		if(at.z == z && at.x >= x0 && at.x < x1 && at.y >= y0 && at.y < y1)
			objects.push_back(mapObject(cb, *object));
	}
	return node;
}

JsonNode reach(const CCallback & cb, const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(cb, params);
	const int turns = intParam(params, "turns", 1);
	if(turns < 0 || turns > MAX_REACH_TURNS)
		throw RequestError{"bad_request", "turns must be from 0 to " + std::to_string(MAX_REACH_TURNS)};
	if(!params["tiles"].isNull() && !params["tiles"].isBool())
		throw RequestError{"bad_request", "tiles must be true or false"};
	const bool withTiles = params["tiles"].isBool() && params["tiles"].Bool();

	// The pathfinder the player's clicks use: fog of war, guards, roads and boats count.
	PathfinderCache pathfinder(&cb, PathfinderOptions(cb));
	const std::shared_ptr<const CPathsInfo> paths = pathfinder.getPathsInfo(hero);

	struct Reached
	{
		const CGObjectInstance * object;
		int turns;
		int moveLeft;
	};
	std::vector<Reached> reached;
	for(const CGObjectInstance * object : cb.getAllVisitableObjs())
	{
		if(object == hero)
			continue;
		const CGPathNode * pathNode = paths->getPathInfo(object->visitablePos());
		if(!pathNode || !pathNode->reachable() || pathNode->turns > turns)
			continue;
		reached.push_back({object, pathNode->turns, pathNode->moveRemains});
	}
	std::stable_sort(reached.begin(), reached.end(), [](const Reached & a, const Reached & b)
	{
		return a.turns != b.turns ? a.turns < b.turns : a.moveLeft > b.moveLeft;
	});

	JsonNode node;
	node["hero"].Integer() = hero->id.getNum();
	node["position"] = position(hero->visitablePos());
	JsonVector & objects = node["objects"].Vector();
	for(const Reached & each : reached)
	{
		JsonNode entry = mapObject(cb, *each.object);
		entry["turns"].Integer() = each.turns;
		entry["move_left"].Integer() = each.moveLeft;
		objects.push_back(entry);
	}

	if(withTiles)
	{
		JsonVector & tiles = node["tiles"].Vector();
		const int3 size = cb.getMapSize();
		for(int z = 0; z < size.z; ++z)
		{
			for(int y = 0; y < size.y; ++y)
			{
				for(int x = 0; x < size.x; ++x)
				{
					const CGPathNode * pathNode = paths->getPathInfo(int3(x, y, z));
					if(!pathNode || !pathNode->reachable() || pathNode->turns > turns)
						continue;
					JsonNode entry;
					entry["position"] = position(int3(x, y, z));
					entry["turns"].Integer() = pathNode->turns;
					entry["move_left"].Integer() = pathNode->moveRemains;
					entry["action"].String() = actionName(pathNode->action);
					tiles.push_back(entry);
				}
			}
		}
	}
	return node;
}

JsonNode route(const CCallback & cb, const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(cb, params);
	const int3 to = parsePosition(params["to"], "to");
	if(!cb.isInTheMap(to))
		throw RequestError{"bad_request", "to is outside the map"};

	const int3 from = hero->visitablePos();
	JsonNode node;
	node["hero"].Integer() = hero->id.getNum();
	node["from"] = position(from);
	node["to"] = position(to);

	if(to == from)
	{
		node["reachable"].Bool() = true;
		node["steps"].Integer() = 0;
		node["turns"].Integer() = 0;
		node["move_left"].Integer() = hero->movementPointsRemaining();
		node["action"].String() = "normal";
		JsonNode stop;
		stop["turn"].Integer() = 0;
		stop["position"] = position(from);
		stop["move_left"].Integer() = hero->movementPointsRemaining();
		node["stops"].Vector().push_back(stop);
		return node;
	}

	PathfinderCache pathfinder(&cb, PathfinderOptions(cb));
	const std::shared_ptr<const CPathsInfo> paths = pathfinder.getPathsInfo(hero);
	CGPath path;
	if(!paths->getPath(path, to) || path.nodes.size() < 2)
	{
		node["reachable"].Bool() = false;
		return node;
	}

	node["reachable"].Bool() = true;
	const CGPathNode & last = path.lastNode();
	node["steps"].Integer() = static_cast<int>(path.nodes.size()) - 1;
	node["turns"].Integer() = last.turns;
	node["move_left"].Integer() = last.moveRemains;
	node["action"].String() = actionName(last.action);
	JsonVector & stops = node["stops"].Vector();
	// The nodes run from the target (first) back to the hero (last); a turn ends where the next node starts a later one.
	for(std::size_t each = path.nodes.size(); each-- > 0;)
	{
		const CGPathNode & step = path.nodes[each];
		if(each > 0 && path.nodes[each - 1].turns == step.turns)
			continue;
		const int3 standing = each == 0 && endsBeside(cb, step) ? path.nodes[1].coord : step.coord;
		JsonNode stop;
		stop["turn"].Integer() = step.turns;
		stop["position"] = position(standing);
		stop["move_left"].Integer() = step.moveRemains;
		stops.push_back(stop);
	}
	return node;
}
}
