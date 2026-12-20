/*
 * BridgeSnapshot.h, part of the onemoreturn bridge for VCMI
 *
 * A player's view of the game as JSON: what they own, the explored map, and
 * where their heroes can go. Every function reads the game state; the caller
 * makes sure it does not change meanwhile.
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../../lib/callback/CCallback.h"
#include "../../lib/json/JsonNode.h"

class CArtifact;
class CBuilding;
class CCreatureSet;
class CGHeroInstance;
class CSpell;
class CGObjectInstance;
class CGTownInstance;
class IMarket;
class ResourceSet;
struct CPathsInfo;

namespace bridge
{
/// A request that failed: a stable code for programs, a message for people.
struct RequestError
{
	std::string code;
	std::string message;
};

JsonNode position(const int3 & pos);

/// "red", "blue", ... or "neutral".
std::string colorName(const PlayerColor & color);

/// "attack", "defense", "spell_power" or "knowledge".
std::string primarySkillName(const PrimarySkill & skill);

/// Primary skill levels listed in PrimarySkill order, keyed by primarySkillName.
JsonNode primarySkills(const std::vector<si32> & levels);

/// The stacks of an army: slot, creature key, name and count.
JsonNode army(const CCreatureSet & creatures);

/// A hero's artifact slot by name: "head", "feet", "mach1", "spellbook", ... or "backpack:N".
std::string slotName(const ArtifactPosition & slot);

/// The slot slotName gives that name, if any.
std::optional<ArtifactPosition> slotByName(const std::string & name);

/// An artifact type as its window shows it: key, name, the hero slots it fits, and its description.
JsonNode artifactType(const CArtifact & type);

/// One of the player's own heroes in full, as the snapshot lists it (without threats).
JsonNode heroDetails(const CCallback & cb, const CGHeroInstance & hero);

/// True when the spell's bonuses are on the hero at his mastery or higher, so the game would skip
/// another cast (as AdventureSpellMechanics::bonusesAlreadyActive, which is private).
bool spellActive(const CGHeroInstance & hero, const CSpell & spell);

/// A price: only the resources it takes.
JsonNode cost(const ResourceSet & amounts);

/// Amounts of every standard resource, and of a mod's resources when held.
JsonNode resourceAmounts(const ResourceSet & amounts);

/// A rough strength: each creature's AI value times its count, summed. It leaves out the hero.
si64 strength(const CCreatureSet & creatures);

/// What a market gives between resources: for each ordered pair of two resources, the lot given and the lot received.
JsonNode marketRates(const IMarket & market);

/// The gold a market asks for an artifact, as its window computes it; nothing when it does not sell it.
std::optional<int> artifactPrice(const IMarket & market, const ArtifactID & artifact);

/// The artifacts a market sells (a Black Market, or a town's Artifact Merchant), as artifactType with a gold cost.
JsonNode artifactGoods(const IMarket & market);

/// True for a building a player may order: a normal one, or the Grail while a hero carrying it visits the town.
bool canOrder(const CGTownInstance & town, const CBuilding & building);

/// The calendar: day counts from 1, plus week, month and day of the week.
JsonNode date(const CCallback & cb);

/// One map object as the callback's player sees it.
JsonNode mapObject(const CCallback & cb, const CGObjectInstance & object);

/// What the callback's player owns: date, resources, income, heroes, towns
/// and other owned objects.
JsonNode snapshot(const CCallback & cb);

/// The explored map in an area: terrain rows and visitable objects.
/// Throws RequestError on a bad area.
JsonNode mapArea(const CCallback & cb, const JsonNode & params);

/// The visitable objects one of the player's heroes can reach within some
/// turns, nearest first, and the objects behind one wall (see wallsReason).
/// Throws RequestError on a bad hero or turn count.
JsonNode reach(const CCallback & cb, const JsonNode & params);

/// A position as messages write it: (x,y,z).
std::string where(const int3 & pos);

/// Why no route reaches `to` from `from`, for a refusal: the objects that end a walk on the nearest way over the
/// explored map, or the rock, water and unexplored tiles that wall it.
std::string wallsReason(const CCallback & cb, const int3 & from, const int3 & to);

/// The tile nearest `to` that a hero can step onto without a visit or a fight, if one is nearer than `from`.
std::optional<int3> nearestStep(const CCallback & cb, const CPathsInfo & paths, const int3 & to, const int3 & from);

/// The heroes of enemy players in sight (partly seen ones too) that may reach a tile on their next turn: within a
/// day's movement (in reach), then within movement_max, half as much again (near reach), each band nearest first.
/// An estimate from what the player sees: a day's movement from the slowest creature seen, explored land at the
/// base cost a tile or a road's cost; skills, artifacts, spells and boats are left out.
JsonNode threats(const CCallback & cb, const int3 & tile);

/// The way one of the player's heroes would walk to a tile, with where each turn ends and the threats there, or what
/// walls it. Throws RequestError on a bad hero or tile.
JsonNode route(const CCallback & cb, const JsonNode & params);
}
