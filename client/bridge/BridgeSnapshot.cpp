/*
 * BridgeSnapshot.cpp, part of the onemoreturn bridge for VCMI
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "BridgeSnapshot.h"

#include "Bridge.h"

#include "../GameInstance.h"

#include "../../lib/CCreatureHandler.h"
#include "../../lib/CPlayerState.h"
#include "../../lib/CSkillHandler.h"
#include "../../lib/GameLibrary.h"
#include "../../lib/IGameSettings.h"
#include "../../lib/ResourceSet.h"
#include "../../lib/RoadHandler.h"
#include "../../lib/bonuses/BonusSelector.h"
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
#include "../../lib/mapObjects/CGCreature.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/mapObjects/CGTownInstance.h"
#include "../../lib/mapObjects/CRewardableObject.h"
#include "../../lib/mapObjects/IMarket.h"
#include "../../lib/mapObjects/MiscObjects.h"
#include "../../lib/mapObjects/IOwnableObject.h"
#include "../../lib/mapObjects/army/CStackInstance.h"
#include "../../lib/mapping/CMapHeader.h"
#include "../../lib/mapping/TerrainTile.h"
#include "../../lib/networkPacks/TradeItem.h"
#include "../../lib/pathfinder/CGPathNode.h"
#include "../../lib/pathfinder/PathfinderCache.h"
#include "../../lib/pathfinder/PathfinderOptions.h"
#include "../../lib/spells/CSpellHandler.h"
#include "../../lib/spells/adventure/AdventureSpellEffect.h"
#include "../../lib/spells/adventure/DimensionDoorEffect.h"
#include "../../lib/spells/adventure/TownPortalEffect.h"
#include "../../lib/texts/ITranslator.h"
#include "../../lib/texts/MetaString.h"

#include <charconv>

namespace bridge
{
namespace
{
constexpr int MAX_AREA_SIDE = 72;
constexpr int MAX_REACH_TURNS = 7;
constexpr std::size_t MAX_BEHIND = 20;
/// Threats list enemy heroes up to STRETCH times their army-speed estimate ("near reach"): Logistics, Boots of
/// Speed, Equestrian's Gloves and stables add up to about half of it again.
constexpr int STRETCH_NUMERATOR = 3;
constexpr int STRETCH_DENOMINATOR = 2;

// Map and campaign texts resolve only through the client's translator.
std::string translated(const std::string & textID)
{
	return GAME->translator().translate(textID);
}

std::string translated(const MetaString & text)
{
	return text.toString(&GAME->translator());
}

JsonNode resources(const ResourceSet & amounts)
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

JsonNode heroPrimarySkills(const CGHeroInstance & hero)
{
	JsonNode node;
	for(const PrimarySkill & skill : PrimarySkill::ALL_SKILLS())
		node[primarySkillName(skill)].Integer() = hero.getPrimSkillLevel(skill);
	return node;
}

/// The hero slots by name. Not ArtifactPosition::encode: on develop it reads a
/// list kept in a different order (spell book first), so it names slot 0 (head)
/// "SPELLBOOK".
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

/// One spell the hero can cast, as his spell book lists it, with what a map spell needs.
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
	const auto * portal = mechanics.getEffectAs<TownPortalEffect>(&hero);
	if(const auto * ranged = mechanics.getEffectAs<AdventureSpellRangedEffect>(&hero))
	{
		// The client's spell book enters target selection for exactly these effects.
		entry["target"].String() = "tile";
		entry["range"]["x"].Integer() = ranged->getRangeX();
		entry["range"]["y"].Integer() = ranged->getRangeY();
	}
	else if(portal && portal->townSelectionAllowed())
		entry["target"].String() = "town";
	else
		entry["target"].String() = "none";
	// Dimension Door needs more movement points than its requirement, Town Portal at least as many.
	if(const auto * door = mechanics.getEffectAs<DimensionDoorEffect>(&hero))
		entry["movement_needed"].Integer() = door->getMovementPointsRequired() + 1;
	else if(portal)
		entry["movement_needed"].Integer() = portal->getMovementPointsRequired();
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

	// What the spell book window lists: the book's spells and those of scrolls and other artifacts.
	node["spellbook"].Bool() = hero.hasSpellbook();
	JsonVector & spells = node["spells"].Vector();
	for(const CSpell * spell : LIBRARY->spellh->getObjects())
		if(spell && !spell->isCreatureAbility() && hero.canCastThisSpell(spell))
			spells.push_back(spellEntry(cb, hero, *spell));

	if(const CGTownInstance * town = hero.getVisitedTown())
		node["town"].Integer() = town->id.getNum();
	node["in_boat"].Bool() = hero.inBoat();
	node["army"] = army(hero);
	node["strength"].Integer() = strength(hero);
	return node;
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
		entry["building"].String() = found->second->getJsonKey();
		entry["name"].String() = found->second->getNameTranslated();
		buildings.push_back(entry);
	}

	const ResourceSet stock = cb.getResourceAmount();
	JsonVector & canBuild = node["can_build"].Vector();
	JsonVector & locked = node["locked"].Vector();
	for(const auto & [id, building] : town.getTown()->buildings)
	{
		if(town.hasBuilt(id) || !canOrder(town, *building))
			continue;
		const EBuildingState state = cb.canBuildStructure(&town, id);
		if(state == EBuildingState::PREREQUIRES || state == EBuildingState::MISSING_BASE)
		{
			JsonNode entry;
			entry["building"].String() = building->getJsonKey();
			entry["name"].String() = building->getNameTranslated();
			entry["cost"] = cost(building->resources);
			// The town window's text: the requirements not built yet, or the building an upgrade needs.
			std::string needs = state == EBuildingState::MISSING_BASE
				? town.getTown()->buildings.at(building->upgrade)->getNameTranslated()
				: town.genBuildingRequirements(id).toString([&town](const BuildingID & each) { return town.getTown()->buildings.at(each)->getNameTranslated(); });
			std::vector<std::string> lines;
			boost::algorithm::split(lines, needs, boost::is_any_of("\n"));
			std::erase_if(lines, [](std::string & line) { boost::algorithm::trim(line); return line.empty(); });
			entry["needs"].String() = boost::algorithm::join(lines, "; ");
			locked.push_back(entry);
			continue;
		}
		if(state != EBuildingState::ALLOWED && state != EBuildingState::NO_RESOURCES)
			continue;
		JsonNode entry;
		entry["building"].String() = building->getJsonKey();
		entry["name"].String() = building->getNameTranslated();
		entry["cost"] = cost(building->resources);
		entry["affordable"].Bool() = stock.canAfford(building->resources);
		const std::string description = building->getDescriptionTranslated();
		if(!description.empty())
			entry["description"].String() = description;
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
		canBuild.push_back(entry);
	}

	JsonVector & recruits = node["recruits"].Vector();
	for(std::size_t level = 0; level < town.creatures.size(); ++level)
	{
		const auto & [available, creatures] = town.creatures[level];
		if(creatures.empty())
			continue;
		// The list holds what its dwellings offer, the best upgrade last.
		const CCreature * creature = creatures.back().toCreature();
		JsonNode entry;
		entry["level"].Integer() = static_cast<int>(level) + 1;
		entry["creature"].String() = creature->getJsonKey();
		entry["name"].String() = creature->getNamePluralTranslated();
		entry["singular"].String() = creature->getNameSingularTranslated();
		entry["available"].Integer() = available;
		entry["cost"] = cost(creature->getFullRecruitCost());
		recruits.push_back(entry);
	}

	node["income"] = resources(town.dailyIncome());
	if(const CGHeroInstance * hero = town.getGarrisonHero())
		node["garrison_hero"].Integer() = hero->id.getNum();
	if(const CGHeroInstance * hero = town.getVisitingHero())
		node["visiting_hero"].Integer() = hero->id.getNum();
	// The garrison row of the town window: the garrison hero's army when there is one (getUpperArmy).
	node["army"] = army(*town.getUpperArmy());
	node["strength"].Integer() = strength(*town.getUpperArmy());
	node["threats"] = threats(cb, town.visitablePos());

	// The war machines the blacksmith (or another building) sells to a hero in the town.
	JsonVector & blacksmith = node["blacksmith"].Vector();
	for(const CArtifact * each : LIBRARY->arth->getObjects())
	{
		if(!each || each->getWarMachine() == CreatureID::NONE || !town.isWarMachineAvailable(each->getId()))
			continue;
		JsonNode entry;
		entry["artifact"].String() = each->getJsonKey();
		entry["name"].String() = each->getNameTranslated();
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

int clampedParam(const JsonNode & params, const std::string & key, int fallback)
{
	const JsonNode & value = params[key];
	if(value.isNull())
		return fallback;
	if(!value.isNumber())
		throw RequestError{"bad_request", key + " must be a number"};
	return static_cast<int>(value.Integer());
}

/// The player's hero that params.hero names. Throws RequestError when it names none.
const CGHeroInstance * ownHero(const CCallback & cb, const JsonNode & params, const std::string & method)
{
	if(!params["hero"].isNumber())
		throw RequestError{"bad_request", method + " needs params.hero, a hero id from snapshot"};
	const ObjectInstanceID heroID(static_cast<int32_t>(params["hero"].Integer()));
	for(const CGHeroInstance * each : cb.getHeroesInfo())
		if(each->id == heroID)
			return each;
	throw RequestError{"bad_hero", "no hero " + std::to_string(heroID.getNum()) + " of this player; see snapshot"};
}

/// What a hero does on arriving at the last node of a path.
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

/// One character per terrain, stable across calls: a letter from the
/// terrain's index, or '*' for terrains past the alphabet.
char terrainLetter(const TerrainTile & tile)
{
	const int index = tile.getTerrainID().getNum();
	return index >= 0 && index < 26 ? static_cast<char>('a' + index) : '*';
}

/// The army of another player's hero or town as the game shows it, exact counts or quantity
/// ranges, and its strength as in strength(), a range counted at its middle. When a count is
/// hidden (Disguise sets it to 0), counts_hidden instead of a strength that would be too low.
void seenArmy(JsonNode & node, const ArmyDescriptor & seen)
{
	JsonVector & stacks = node["army"].Vector();
	si64 total = 0;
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
		{
			entry["count"].Integer() = stack.getCount();
			total += static_cast<si64>(creature->getAIValue()) * stack.getCount();
		}
		else if(!seen.isDetailed)
		{
			// A rough count holds the quantity id; 0 means unknown.
			const auto quantity = static_cast<CCreature::CreatureQuantityId>(stack.getCount());
			if(quantity >= CCreature::CreatureQuantityId::FEW && quantity <= CCreature::CreatureQuantityId::LEGION)
			{
				entry["quantity"].String() = CCreature::getQuantityRangeStringForId(quantity);
				total += static_cast<si64>(creature->getAIValue()) * CCreature::estimateCreatureCount(stack.getCount());
			}
			else
				hidden = true;
		}
		else
			hidden = true;
		stacks.push_back(entry);
	}
	if(hidden)
		node["counts_hidden"].Bool() = true;
	else
		node["strength"].Integer() = total;
}

/// A hero of another player whose own tile is unexplored. The map draws the explored part of his
/// 3x2 sprite (class and flag), but hover and right-click need his tile explored, so his name,
/// identity and army stay unknown.
bool partlySeen(const CCallback & cb, const CGHeroInstance & hero)
{
	return hero.ID == Obj::HERO && hero.getOwner() != *cb.getPlayerID() && !cb.isVisible(hero.visitablePos());
}

/// What the sprite of a partly seen hero tells: "Knight-class hero", his class, flag and tile.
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

/// Another player's hero as the player sees him: class, army as the game shows it (exact under
/// Visions), the stats last seen fighting him, and his stats under Visions or in a battle against
/// him. False when the game gives nothing; throws std::runtime_error for a hero out of sight.
bool seenHero(const CCallback & cb, const CGHeroInstance & hero, JsonNode & node, InfoAboutHero & info)
{
	const PlayerColor player = *cb.getPlayerID();
	const bool enemy = cb.getPlayerRelations(player, hero.getOwner()) == PlayerRelations::ENEMIES;
	const CGHeroInstance * viewer = enemy ? visionsViewer(cb, hero, BonusCustomSubtype::visionsHeroes) : nullptr;
	if(!cb.getHeroInfo(&hero, info, viewer))
		return false;
	seenArmy(node, info.army);
	if(info.hclass)
		node["class"].String() = info.hclass->getJsonKey();
	if(!enemy)
		return true;
	if(std::optional<JsonNode> fought = seenInBattleJson(player, hero.getHeroTypeID()))
		node["seen_in_battle"] = *fought;
	if(info.details)
	{
		// DETAILED from the Visions viewer, INBATTLE while the player fights him (manaLimit is -1 outside battle).
		node["details"].String() = viewer ? "visions" : "battle";
		node["primary"] = primarySkills(info.details->primskills);
		node["mana"].Integer() = info.details->mana;
		if(info.details->manaLimit >= 0)
			node["mana_max"].Integer() = info.details->manaLimit;
		node["morale"].Integer() = info.details->morale;
		node["luck"].Integer() = info.details->luck;
	}
	return true;
}

/// A mine's guards as its hover text shows them: a quantity range per stack, strength counted
/// as for a monster.
void mineGuards(JsonNode & node, const CGMine & mine)
{
	if(mine.stacksCount() == 0)
		return;
	JsonVector & guards = node["guards"].Vector();
	for(const auto & [slot, stack] : mine.Slots())
	{
		const CCreature * creature = stack->getCreature();
		const auto quantity = stack->getQuantityID();
		JsonNode entry;
		entry["creature"].String() = creature->getJsonKey();
		entry["name"].String() = creature->getNamePluralTranslated();
		entry["quantity"].String() = CCreature::getQuantityRangeStringForId(quantity);
		entry["strength"].Integer() = static_cast<si64>(creature->getAIValue()) * CCreature::estimateCreatureCount(static_cast<ui32>(quantity));
		guards.push_back(entry);
	}
}

/// A guarded reward object's guards as its popup shows them: exact counts per creature, only once
/// the player's team has scouted it and the game setting shows them.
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
		entry["strength"].Integer() = static_cast<si64>(creature->getAIValue()) * count;
		guards.push_back(entry);
	}
}

/// Whether a hero can stand on the tile, by the pathfinder's rule (PathfinderUtil::evaluateAccessibility): a tile
/// with an object to visit, unless one is visited from beside it, else a tile without an obstacle.
bool standableTile(const CCallback & cb, const TerrainTile & tile)
{
	if(!tile.entrableTerrain())
		return false;
	if(!tile.visitable())
		return !tile.blocked();
	for(const ObjectInstanceID & id : tile.visitableObjects)
	{
		const CGObjectInstance * object = cb.tryGetObj(id);
		// A town is blockVisit, but a hero that visits it moves onto its gate.
		if(object && object->isBlockedVisitable() && object->ID != Obj::TOWN)
			return false;
	}
	return true;
}

/// A tile a search of the explored map may cross: land that is not an obstacle.
bool walkable(const CCallback & cb, const int3 & tile)
{
	if(!cb.isInTheMap(tile) || !cb.isVisible(tile))
		return false;
	const TerrainTile * terrain = cb.getTile(tile);
	return terrain->entrableTerrain() && (terrain->visitable() || !terrain->blocked());
}

/// Where the pathfinder ends a path that enters the tile: an object to visit there, else a monster guarding the
/// tile. Null for a plain tile.
const CGObjectInstance * wallAt(const CCallback & cb, const int3 & tile)
{
	for(const ObjectInstanceID & id : cb.getTile(tile)->visitableObjects)
		if(const CGObjectInstance * object = cb.tryGetObj(id))
			return object;
	const std::vector<const CGObjectInstance *> guards = cb.getGuardingCreatures(tile);
	return guards.empty() ? nullptr : guards.front();
}

/// The ways from one tile over the explored land of its level, with the fewest walls (wallAt) a walk meets, then
/// the fewest steps. Rock, water and unexplored tiles are impassable; every object counts as passable once met,
/// as a visit or a fight may clear it.
class Ways
{
public:
	/// What a walk meets on the best way to a tile.
	struct Way
	{
		std::vector<const CGObjectInstance *> walls; ///< In the order a walk meets them.
		int steps = 0;
	};

	Ways(const CCallback & cb, const int3 & from)
		: cb(cb)
		, from(from)
		, width(cb.getMapSize().x)
		, nodes(static_cast<std::size_t>(cb.getMapSize().x * cb.getMapSize().y))
	{
		using Entry = std::tuple<int, int, int>;
		std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
		Node & start = nodes.at(index(from));
		start.walls = 0;
		start.steps = 0;
		start.wallKnown = true;
		open.emplace(0, 0, index(from));
		while(!open.empty())
		{
			const auto [walls, steps, at] = open.top();
			open.pop();
			const Node & node = nodes.at(at);
			if(walls != node.walls || steps != node.steps)
				continue;
			for(const int3 & dir : int3::getDirs())
			{
				const int3 next = tileAt(at) + dir;
				if(!walkable(cb, next))
					continue;
				Node & reached = nodes.at(index(next));
				const CGObjectInstance * wall = wallOf(next);
				const int nextWalls = walls + (wall && wall != node.wall ? 1 : 0);
				const int nextSteps = steps + 1;
				if(std::tie(nextWalls, nextSteps) >= std::tie(reached.walls, reached.steps))
					continue;
				reached.walls = nextWalls;
				reached.steps = nextSteps;
				reached.previous = at;
				open.emplace(reached.walls, reached.steps, index(next));
			}
		}
	}

	/// The best way to stand beside `target` and then step onto it or visit it. The objects at `target` do not count.
	std::optional<Way> wayTo(const int3 & target) const
	{
		if(target.z != from.z || !cb.isInTheMap(target))
			return std::nullopt;
		if(target == from)
			return Way{};
		const CGObjectInstance * guard = nullptr;
		std::vector<const CGObjectInstance *> own;
		if(cb.isVisible(target))
		{
			for(const ObjectInstanceID & id : cb.getTile(target)->visitableObjects)
				if(const CGObjectInstance * object = cb.tryGetObj(id))
					own.push_back(object);
			const std::vector<const CGObjectInstance *> guards = cb.getGuardingCreatures(target);
			if(!guards.empty())
				guard = guards.front();
		}
		const auto ownObject = [&own](const CGObjectInstance * object) { return object && vstd::contains(own, object); };

		int best = -1;
		int bestWalls = std::numeric_limits<int>::max();
		int bestSteps = std::numeric_limits<int>::max();
		for(const int3 & dir : int3::getDirs())
		{
			const int3 beside = target + dir;
			if(!cb.isInTheMap(beside))
				continue;
			const Node & node = nodes.at(index(beside));
			if(node.walls == std::numeric_limits<int>::max())
				continue;
			const bool guarded = guard && !ownObject(guard) && guard != node.wall;
			const int walls = node.walls + (guarded ? 1 : 0) - (ownObject(node.wall) ? 1 : 0);
			if(std::tie(walls, node.steps) < std::tie(bestWalls, bestSteps))
			{
				best = index(beside);
				bestWalls = walls;
				bestSteps = node.steps;
			}
		}
		if(best < 0)
			return std::nullopt;

		Way way;
		way.steps = bestSteps + 1;
		way.walls = wallsOn(best, ownObject);
		if(guard && !ownObject(guard) && guard != nodes.at(best).wall)
			way.walls.push_back(guard);
		return way;
	}

	/// The way to a tile nearer `target` than the start with the fewest walls, then the nearest, then the fewest steps.
	std::optional<Way> toward(const int3 & target) const
	{
		const double start = from.dist2d(target);
		int best = -1;
		std::tuple<int, double, int> bestKey(std::numeric_limits<int>::max(), start, 0);
		for(int at = 0; at < static_cast<int>(nodes.size()); ++at)
		{
			const Node & node = nodes.at(at);
			if(node.walls == std::numeric_limits<int>::max())
				continue;
			const double distance = tileAt(at).dist2d(target);
			const std::tuple<int, double, int> key(node.walls, distance, node.steps);
			if(distance < start && key < bestKey)
			{
				best = at;
				bestKey = key;
			}
		}
		if(best < 0)
			return std::nullopt;
		Way way;
		way.steps = nodes.at(best).steps;
		way.walls = wallsOn(best, [](const CGObjectInstance *) { return false; });
		return way;
	}

private:
	/// The walls on the way to a node, in the order a walk meets them, without those `skip` accepts.
	std::vector<const CGObjectInstance *> wallsOn(int last, const std::function<bool(const CGObjectInstance *)> & skip) const
	{
		std::vector<const CGObjectInstance *> walls;
		for(int at = last; at >= 0; at = nodes.at(at).previous)
		{
			const Node & node = nodes.at(at);
			const CGObjectInstance * before = node.previous >= 0 ? nodes.at(node.previous).wall : nullptr;
			if(node.wall && node.wall != before && !skip(node.wall))
				walls.push_back(node.wall);
		}
		std::reverse(walls.begin(), walls.end());
		return walls;
	}

	struct Node
	{
		int walls = std::numeric_limits<int>::max();
		int steps = std::numeric_limits<int>::max();
		int previous = -1;
		const CGObjectInstance * wall = nullptr;
		bool wallKnown = false;
	};

	int index(const int3 & tile) const
	{
		return tile.x + tile.y * width;
	}

	int3 tileAt(int at) const
	{
		return int3(at % width, at / width, from.z);
	}

	const CGObjectInstance * wallOf(const int3 & tile)
	{
		Node & node = nodes.at(index(tile));
		if(!node.wallKnown)
		{
			node.wall = wallAt(cb, tile);
			node.wallKnown = true;
		}
		return node.wall;
	}

	const CCallback & cb;
	int3 from;
	int width;
	std::vector<Node> nodes;
};

/// "Crystal (57) at (18,0,0)", for messages.
std::string named(const CCallback & cb, const CGObjectInstance & object)
{
	const std::string at = " (" + std::to_string(object.id.getNum()) + ") at " + where(object.visitablePos());
	// A walk cannot pass the player's own hero; meeting it ends the walk.
	const auto * hero = dynamic_cast<const CGHeroInstance *>(&object);
	if(hero && hero->getOwner() == cb.getPlayerID())
		return "your own hero " + translated(hero->getNameTextID()) + at + " (move it first)";
	return mapObject(cb, object)["name"].String() + at;
}

/// Why no route reaches `to` from `from`, and the walls on the nearest way when there is one.
std::pair<std::string, std::vector<const CGObjectInstance *>> walledBy(const CCallback & cb, const int3 & from, const int3 & to)
{
	const auto listed = [&cb](const std::vector<const CGObjectInstance *> & walls)
	{
		std::string text;
		for(std::size_t each = 0; each < walls.size() && each < 3; ++each)
			text += (each > 0 ? ", then " : "") + named(cb, *walls[each]);
		if(walls.size() > 3)
			text += ", and " + std::to_string(walls.size() - 3) + " more";
		return text + "; a walk ends at an object on the way (a visit, or a fight with a monster or hero), then it can go on";
	};
	if(!cb.isVisible(to))
	{
		const std::optional<Ways::Way> way = to.z == from.z ? Ways(cb, from).toward(to) : std::nullopt;
		if(way && !way->walls.empty())
			return {"that tile is not explored, and every way nearer to it over the explored map is walled by " + listed(way->walls), way->walls};
		return {"that tile is not explored", {}};
	}
	if(to.z != from.z)
		return {"that tile is on the other level of the map; a way there leads through a subterranean gate or a monolith", {}};
	const TerrainTile * tile = cb.getTile(to);
	if(tile->blocked() && !tile->visitable())
		return {"that tile is an obstacle with nothing to visit", {}};
	if(!tile->entrableTerrain())
		return {"that tile is water or rock", {}};
	const std::optional<Ways::Way> way = Ways(cb, from).wayTo(to);
	if(!way)
		return {"no way over the explored map reaches it: rock, water or unexplored tiles wall it", {}};
	if(way->walls.empty())
		return {"the explored map shows a way with no object on it, yet the pathfinder finds no route there", {}};
	return {"the nearest way over the explored map is walled by " + listed(way->walls), way->walls};
}

/// The movement points an enemy walk spends from `from` to the next tile, estimated: off road the base cost, on a
/// road the road's cost, a diagonal times the square root of two. Skills and terrain are left out.
int walkCost(const CCallback & cb, const TerrainTile & from, const TerrainTile & to, bool diagonal)
{
	const int base = cb.getSettings().getInteger(EGameSettings::HEROES_MOVEMENT_COST_BASE);
	const int cost = from.hasRoad() && to.hasRoad() ? static_cast<int>(from.getRoad()->movementCost) : base;
	return diagonal ? static_cast<int>(cost * M_SQRT2) : cost;
}

/// A tile an enemy hero may cross in the threat estimate: explored land that is not an obstacle and holds no
/// monster or hero.
bool crossable(const CCallback & cb, const int3 & tile)
{
	if(!walkable(cb, tile))
		return false;
	for(const ObjectInstanceID & id : cb.getTile(tile)->visitableObjects)
	{
		const CGObjectInstance * object = cb.tryGetObj(id);
		if(dynamic_cast<const CGCreature *>(object) || dynamic_cast<const CGHeroInstance *>(object))
			return false;
	}
	return true;
}
}

JsonNode resourceAmounts(const ResourceSet & amounts)
{
	return resources(amounts);
}

std::string slotName(const ArtifactPosition & slot)
{
	if(ArtifactUtils::isSlotBackpack(slot))
		return "backpack:" + std::to_string(slot.getNum() - ArtifactPosition::BACKPACK_START);
	auto found = slotNames().find(slot);
	return found != slotNames().end() ? found->second : "slot" + std::to_string(slot.getNum());
}

std::optional<ArtifactPosition> slotByName(const std::string & name)
{
	for(const auto & [slot, each] : slotNames())
		if(each == name)
			return slot;
	const std::string prefix = "backpack:";
	if(name.starts_with(prefix))
	{
		int index = -1;
		const char * digits = name.data() + prefix.size();
		const auto [end, error] = std::from_chars(digits, name.data() + name.size(), index);
		if(error == std::errc() && end == name.data() + name.size() && index >= 0)
			return ArtifactPosition(ArtifactPosition::BACKPACK_START + index);
	}
	return std::nullopt;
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

JsonNode heroDetails(const CCallback & cb, const CGHeroInstance & each)
{
	return hero(cb, each);
}

std::optional<int> artifactPrice(const IMarket & market, const ArtifactID & artifact)
{
	int gold = 0;
	int count = 0;
	if(!market.getOffer(GameResID::GOLD, artifact.getNum(), gold, count, EMarketMode::RESOURCE_ARTIFACT) || count < 1)
		return std::nullopt;
	return gold;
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

si64 strength(const CCreatureSet & creatures)
{
	si64 total = 0;
	for(const auto & [slot, stack] : creatures.Slots())
		total += static_cast<si64>(stack->getCreature()->getAIValue()) * stack->getCount();
	return total;
}

JsonNode position(const int3 & pos)
{
	JsonNode node;
	node["x"].Integer() = pos.x;
	node["y"].Integer() = pos.y;
	node["z"].Integer() = pos.z;
	return node;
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

bool canOrder(const CGTownInstance & town, const CBuilding & building)
{
	if(building.mode == CBuilding::BUILD_NORMAL)
		return true;
	const CGHeroInstance * visitor = town.getVisitingHero();
	return building.mode == CBuilding::BUILD_GRAIL && visitor && visitor->hasArt(ArtifactID::GRAIL);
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

// What the scenario window tells every player: the map's name and story, and how to win and lose.
JsonNode scenario(const CCallback & cb)
{
	JsonNode node;
	if(const CMapHeader * header = cb.getMapHeader())
	{
		node["name"].String() = translated(header->name);
		node["description"].String() = translated(header->description);
		node["victory"].String() = translated(header->victoryMessage);
		node["loss"].String() = translated(header->defeatMessage);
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
	// What the player reads when hovering over the object, its lines joined on one line.
	const std::string hover = translated(object.getHoverText(*cb.getPlayerID()));
	std::vector<std::string> lines;
	boost::algorithm::split(lines, hover, boost::is_any_of("\n"));
	for(auto & line : lines)
		boost::algorithm::trim(line);
	std::erase_if(lines, [](const std::string & line) { return line.empty(); });
	node["name"].String() = boost::algorithm::join(lines, "; ");
	node["position"] = position(object.visitablePos());
	if(object.getOwner().isValidPlayer())
		node["owner"].String() = object.getOwner().toString();

	const bool foreign = object.getOwner() != *cb.getPlayerID();
	if(const auto * monster = dynamic_cast<const CGCreature *>(&object))
	{
		node["creature"].String() = monster->getCreature()->getJsonKey();
		if(!monster->Slots().empty())
		{
			const auto quantity = monster->Slots().begin()->second->getQuantityID();
			node["quantity"].String() = CCreature::getQuantityRangeStringForId(quantity);
			node["strength"].Integer() = static_cast<si64>(monster->getCreature()->getAIValue()) * CCreature::estimateCreatureCount(static_cast<ui32>(quantity));
			// Under Visions the hover text gives the exact count.
			if(const CGHeroInstance * viewer = visionsViewer(cb, *monster, BonusCustomSubtype::visionsMonsters))
			{
				const int count = monster->Slots().begin()->second->getCount();
				node["name"].String() = translated(monster->getHoverText(viewer));
				node["count"].Integer() = count;
				node["strength"].Integer() = static_cast<si64>(monster->getCreature()->getAIValue()) * count;
				node["details"].String() = "visions";
			}
		}
	}
	else if(hero)
	{
		if(hero->ID == Obj::HERO)
			node["hero"].String() = hero->getHeroTypeID().toHeroType()->getJsonKey();
		InfoAboutHero info;
		try
		{
			if(foreign && hero->ID == Obj::HERO)
				seenHero(cb, *hero, node, info);
		}
		catch(const std::runtime_error & e) // getHeroInfo throws for a hero whose tile the player has not explored
		{
			logGlobal->warn("Bridge: no info on hero %d at %s: %s", hero->id.getNum(), hero->visitablePos().toString(), e.what());
		}
	}
	else if(const auto * town = dynamic_cast<const CGTownInstance *>(&object))
	{
		node["faction"].String() = town->getFaction()->getJsonKey();
		InfoAboutTown info;
		try
		{
			if(foreign && cb.getTownInfo(town, info))
			{
				seenArmy(node, info.army);
				// 0 none, 1 fort, 2 citadel, 3 castle; walls, moat and arrow towers fight for the defender
				node["fort_level"].Integer() = info.fortLevel;
			}
		}
		catch(const std::runtime_error &) // getTownInfo throws for a town not visible to the player
		{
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
	node["resources"] = resources(cb.getResourceAmount());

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
	node["income"] = resources(income);

	JsonVector & heroes = node["heroes"].Vector();
	for(const CGHeroInstance * each : cb.getHeroesInfo())
	{
		JsonNode entry = hero(cb, *each);
		entry["threats"] = threats(cb, each->visitablePos());
		heroes.push_back(entry);
	}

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

JsonNode mapArea(const CCallback & cb, const JsonNode & params)
{
	const int3 size = cb.getMapSize();
	const int z = clampedParam(params, "z", 0);
	if(z < 0 || z >= size.z)
		throw RequestError{"bad_request", "z must be from 0 to " + std::to_string(size.z - 1)};

	const int x0 = std::clamp(clampedParam(params, "x", 0), 0, size.x - 1);
	const int y0 = std::clamp(clampedParam(params, "y", 0), 0, size.y - 1);
	const int width = std::min(clampedParam(params, "width", size.x - x0), size.x - x0);
	const int height = std::min(clampedParam(params, "height", size.y - y0), size.y - y0);
	if(width < 1 || height < 1)
		throw RequestError{"bad_request", "width and height must be at least 1"};
	if(width > MAX_AREA_SIDE || height > MAX_AREA_SIDE)
		throw RequestError{"bad_request", "an area is at most " + std::to_string(MAX_AREA_SIDE) + " by " + std::to_string(MAX_AREA_SIDE) + " tiles; pass x, y, width and height"};

	JsonNode node;
	node["size"]["width"].Integer() = size.x;
	node["size"]["height"].Integer() = size.y;
	node["size"]["levels"].Integer() = size.z;
	node["area"]["x"].Integer() = x0;
	node["area"]["y"].Integer() = y0;
	node["area"]["z"].Integer() = z;
	node["area"]["width"].Integer() = width;
	node["area"]["height"].Integer() = height;

	JsonNode & legend = node["legend"];
	legend.Struct();
	JsonVector & rows = node["rows"].Vector();
	for(int y = y0; y < y0 + height; ++y)
	{
		std::string row;
		row.reserve(width);
		for(int x = x0; x < x0 + width; ++x)
		{
			const int3 tilePos(x, y, z);
			if(!cb.isVisible(tilePos))
			{
				row += '?';
				continue;
			}
			const TerrainTile * tile = cb.getTile(tilePos);
			const char letter = terrainLetter(*tile);
			legend[std::string(1, letter)].String() = letter == '*' ? "other" : tile->getTerrain()->getJsonKey();
			const bool standable = standableTile(cb, *tile);
			if(standable && tile->hasRoad())
			{
				legend["="].String() = "road";
				row += '=';
				continue;
			}
			row += standable || letter == '*' ? letter : static_cast<char>(std::toupper(letter));
		}
		rows.push_back(JsonNode(row));
	}

	JsonVector & objects = node["objects"].Vector();
	for(const CGObjectInstance * object : cb.getAllVisitableObjs())
	{
		const int3 at = object->visitablePos();
		if(at.z == z && at.x >= x0 && at.x < x0 + width && at.y >= y0 && at.y < y0 + height)
			objects.push_back(mapObject(cb, *object));
	}
	return node;
}

JsonNode reach(const CCallback & cb, const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(cb, params, "reach");
	const int turns = clampedParam(params, "turns", 1);
	if(turns < 0 || turns > MAX_REACH_TURNS)
		throw RequestError{"bad_request", "turns must be from 0 to " + std::to_string(MAX_REACH_TURNS)};

	// The same pathfinder the player's clicks use: fog of war, guards, roads and boats count.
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

	// Objects no route reaches whose way has one wall, as near as a walk at full movement covers in the turns asked.
	const int base = cb.getSettings().getInteger(EGameSettings::HEROES_MOVEMENT_COST_BASE);
	const int maxSteps = hero->movementPointsLimit() / base * (turns + 1);
	const Ways ways(cb, hero->visitablePos());
	struct Behind
	{
		const CGObjectInstance * object;
		const CGObjectInstance * wall;
		int steps;
	};
	std::vector<Behind> behind;
	for(const CGObjectInstance * object : cb.getAllVisitableObjs())
	{
		if(object == hero)
			continue;
		const CGPathNode * pathNode = paths->getPathInfo(object->visitablePos());
		if(pathNode && pathNode->reachable())
			continue;
		const std::optional<Ways::Way> way = ways.wayTo(object->visitablePos());
		if(way && way->walls.size() == 1 && way->steps <= maxSteps)
			behind.push_back({object, way->walls.front(), way->steps});
	}
	std::stable_sort(behind.begin(), behind.end(), [](const Behind & a, const Behind & b) { return a.steps < b.steps; });
	JsonVector & beyond = node["behind"].Vector();
	for(std::size_t each = 0; each < behind.size() && each < MAX_BEHIND; ++each)
	{
		JsonNode entry = mapObject(cb, *behind[each].object);
		entry["steps"].Integer() = behind[each].steps;
		entry["wall"] = mapObject(cb, *behind[each].wall);
		beyond.push_back(entry);
	}
	return node;
}

std::string where(const int3 & pos)
{
	return "(" + std::to_string(pos.x) + "," + std::to_string(pos.y) + "," + std::to_string(pos.z) + ")";
}

std::string wallsReason(const CCallback & cb, const int3 & from, const int3 & to)
{
	return walledBy(cb, from, to).first;
}

std::optional<int3> nearestStep(const CCallback & cb, const CPathsInfo & paths, const int3 & to, const int3 & from)
{
	std::optional<int3> best;
	const CGPathNode * bestNode = nullptr;
	double bestDistance = from.dist2d(to);
	const int3 sizes = cb.getMapSize();
	for(int x = 0; x < sizes.x; ++x)
	{
		for(int y = 0; y < sizes.y; ++y)
		{
			const int3 tile(x, y, to.z);
			const CGPathNode * node = paths.getPathInfo(tile);
			// A plain step only: no object to visit, no fight, no boarding, no monster guarding the tile.
			if(!node || !node->reachable() || node->action != EPathNodeAction::NORMAL || cb.guardingCreaturePosition(tile) != int3(-1, -1, -1))
				continue;
			const double distance = tile.dist2d(to);
			const bool nearer = distance < bestDistance;
			const bool asNear = bestNode && distance == bestDistance
				&& (node->turns < bestNode->turns || (node->turns == bestNode->turns && node->moveRemains > bestNode->moveRemains));
			if(nearer || asNear)
			{
				best = tile;
				bestNode = node;
				bestDistance = distance;
			}
		}
	}
	return best;
}

JsonNode threats(const CCallback & cb, const int3 & tile)
{
	JsonNode list;
	list.Vector();
	if(!cb.isInTheMap(tile) || !cb.isVisible(tile))
		return list;

	struct Enemy
	{
		const CGHeroInstance * hero;
		JsonNode entry;
		int movement;
		int movementMax;
		int cost;
	};
	std::vector<Enemy> enemies;
	const PlayerColor player = *cb.getPlayerID();
	const JsonVector & table = cb.getSettings().getValue(EGameSettings::HEROES_MOVEMENT_POINTS_LAND).Vector();
	int farthest = 0;
	for(const CGObjectInstance * object : cb.getAllVisitableObjs())
	{
		const auto * hero = dynamic_cast<const CGHeroInstance *>(object);
		if(!hero || hero->ID != Obj::HERO || hero->visitablePos().z != tile.z || cb.getPlayerRelations(player, hero->getOwner()) != PlayerRelations::ENEMIES)
			continue;
		// A day's movement for the slowest creature the hero is seen with, as TurnInfo reads the table;
		// the table's top value when his army is unknown.
		std::size_t slowest = table.size() - 1;
		JsonNode entry;
		if(partlySeen(cb, *hero))
			partlySeenHero(entry, *hero);
		else
		{
			JsonNode seen;
			InfoAboutHero info;
			try
			{
				if(!seenHero(cb, *hero, seen, info))
					continue;
			}
			catch(const std::runtime_error & e) // getHeroInfo throws for a hero whose tile the player has not explored
			{
				logGlobal->warn("Bridge: threats leave out hero %d at %s: %s", hero->id.getNum(), hero->visitablePos().toString(), e.what());
				continue;
			}
			for(const auto & [slot, stack] : info.army)
				if(const CCreature * creature = stack.getCreature())
					slowest = std::min<std::size_t>(slowest, creature->getMovementRange());
			entry["id"].Integer() = hero->id.getNum();
			entry["name"].String() = translated(hero->getNameTextID());
			entry["owner"].String() = hero->getOwner().toString();
			entry["position"] = position(hero->visitablePos());
			for(const std::string key : {"class", "army", "strength", "counts_hidden", "seen_in_battle", "details", "primary", "mana", "mana_max", "morale", "luck"})
				if(seen.Struct().count(key))
					entry[key] = seen[key];
		}
		const int movement = static_cast<int>(table.at(slowest).Integer());
		Enemy enemy{hero, std::move(entry), movement, movement * STRETCH_NUMERATOR / STRETCH_DENOMINATOR, std::numeric_limits<int>::max()};
		farthest = std::max(farthest, enemy.movementMax);
		enemies.push_back(std::move(enemy));
	}
	if(enemies.empty())
		return list;

	// Movement points from each tile to `tile`, the way an enemy hero walks there.
	const int width = cb.getMapSize().x;
	const auto index = [width](const int3 & at) { return at.x + at.y * width; };
	std::vector<int> cost(static_cast<std::size_t>(width * cb.getMapSize().y), std::numeric_limits<int>::max());
	using Entry = std::pair<int, int>;
	std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
	cost.at(index(tile)) = 0;
	open.emplace(0, index(tile));
	while(!open.empty())
	{
		const auto [spent, at] = open.top();
		open.pop();
		if(spent != cost.at(at))
			continue;
		if(spent > farthest)
			break;
		const int3 here(at % width, at / width, tile.z);
		for(const int3 & dir : int3::getDirs())
		{
			const int3 next = here + dir;
			if(!crossable(cb, next))
				continue;
			const int total = spent + walkCost(cb, *cb.getTile(next), *cb.getTile(here), dir.x != 0 && dir.y != 0);
			if(total < cost.at(index(next)))
			{
				cost.at(index(next)) = total;
				open.emplace(total, index(next));
			}
		}
	}

	const int base = cb.getSettings().getInteger(EGameSettings::HEROES_MOVEMENT_COST_BASE);
	for(Enemy & enemy : enemies)
	{
		const int3 at = enemy.hero->visitablePos();
		for(const int3 & dir : int3::getDirs())
		{
			const int3 first = at + dir;
			if(!cb.isInTheMap(first) || cost.at(index(first)) == std::numeric_limits<int>::max())
				continue;
			// A partly seen hero stands on an unexplored tile, which getTile refuses: its first step costs the base.
			const bool diagonal = dir.x != 0 && dir.y != 0;
			const int step = cb.isVisible(at)
				? walkCost(cb, *cb.getTile(at), *cb.getTile(first), diagonal)
				: (diagonal ? static_cast<int>(base * M_SQRT2) : base);
			enemy.cost = std::min(enemy.cost, cost.at(index(first)) + step);
		}
	}
	std::erase_if(enemies, [](const Enemy & enemy) { return enemy.cost > enemy.movementMax; });
	// In reach (within the army-speed estimate) before near reach, then the nearest first.
	std::stable_sort(enemies.begin(), enemies.end(), [](const Enemy & a, const Enemy & b)
	{
		return std::make_tuple(a.cost > a.movement, a.cost) < std::make_tuple(b.cost > b.movement, b.cost);
	});
	for(Enemy & enemy : enemies)
	{
		enemy.entry["movement"].Integer() = enemy.movement;
		enemy.entry["movement_max"].Integer() = enemy.movementMax;
		enemy.entry["cost"].Integer() = enemy.cost;
		list.Vector().push_back(enemy.entry);
	}
	return list;
}

JsonNode route(const CCallback & cb, const JsonNode & params)
{
	const CGHeroInstance * hero = ownHero(cb, params, "route");
	const JsonNode & target = params["to"];
	if(!target["x"].isNumber() || !target["y"].isNumber() || !target["z"].isNumber())
		throw RequestError{"bad_request", "route needs params.to, a position {x, y, z}"};
	const int3 to(static_cast<int>(target["x"].Integer()), static_cast<int>(target["y"].Integer()), static_cast<int>(target["z"].Integer()));
	if(!cb.isInTheMap(to))
		throw RequestError{"bad_request", "to is outside the map"};

	const int3 from = hero->visitablePos();
	JsonNode node;
	node["hero"].Integer() = hero->id.getNum();
	node["from"] = position(from);
	node["to"] = position(to);

	PathfinderCache pathfinder(&cb, PathfinderOptions(cb));
	const std::shared_ptr<const CPathsInfo> paths = pathfinder.getPathsInfo(hero);
	CGPath path;
	if(to == from || (paths->getPath(path, to) && path.nodes.size() > 1))
	{
		node["reachable"].Bool() = true;
		JsonVector & stops = node["stops"].Vector();
		if(to == from)
		{
			node["steps"].Integer() = 0;
			node["turns"].Integer() = 0;
			node["move_left"].Integer() = hero->movementPointsRemaining();
			node["action"].String() = "normal";
			JsonNode stop;
			stop["turn"].Integer() = 0;
			stop["position"] = position(from);
			stop["move_left"].Integer() = hero->movementPointsRemaining();
			stop["threats"] = threats(cb, from);
			stops.push_back(stop);
			return node;
		}
		const CGPathNode & last = path.lastNode();
		node["steps"].Integer() = static_cast<int>(path.nodes.size()) - 1;
		node["turns"].Integer() = last.turns;
		node["move_left"].Integer() = last.moveRemains;
		node["action"].String() = actionName(last.action);
		// The nodes run from the target (first) back to the hero (last); a turn ends where the next node starts a later one.
		for(std::size_t each = path.nodes.size(); each-- > 0;)
		{
			const CGPathNode & step = path.nodes[each];
			if(each > 0 && path.nodes[each - 1].turns == step.turns)
				continue;
			// An object that blocks its tile is visited or fought from the node before it.
			const bool beside = each == 0 && !standableTile(cb, *cb.getTile(step.coord));
			const int3 standing = beside ? path.nodes[1].coord : step.coord;
			JsonNode stop;
			stop["turn"].Integer() = step.turns;
			stop["position"] = position(standing);
			stop["move_left"].Integer() = step.moveRemains;
			stop["threats"] = threats(cb, standing);
			stops.push_back(stop);
		}
		return node;
	}

	node["reachable"].Bool() = false;
	const auto [reason, walls] = walledBy(cb, from, to);
	node["reason"].String() = reason;
	JsonVector & list = node["walls"].Vector();
	for(const CGObjectInstance * wall : walls)
		list.push_back(mapObject(cb, *wall));
	if(const std::optional<int3> nearest = nearestStep(cb, *paths, to, from))
		node["nearest"] = position(*nearest);
	return node;
}
}
