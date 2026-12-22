/*
 * BridgeView.h, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../../lib/callback/CCallback.h"
#include "../../lib/json/JsonNode.h"

class CArmedInstance;
class CArtifact;
class CBuilding;
class CCreatureSet;
class CGObjectInstance;
class IMarket;
class ResourceSet;

/// A player's view of the game as JSON, read through that player's callback, so the fog of war applies.
/// The caller holds the game state still while a function reads it.
namespace bridge
{
/// A request that failed: a stable code for programs, a message for logs.
struct RequestError
{
	std::string code;
	std::string message;
};

JsonNode position(const int3 & pos);

/// A building's key: its faction's key, a dot and its own name, such as core:necropolis.mageGuild1.
std::string buildingKey(const CBuilding & building);

/// A position {x, y, z} from a request. Throws RequestError naming the parameter when node is not one.
int3 parsePosition(const JsonNode & node, const std::string & name);

/// "red", "blue", ... or "neutral".
std::string colorName(const PlayerColor & color);

/// "attack", "defense", "spell_power" or "knowledge".
std::string primarySkillName(const PrimarySkill & skill);

/// Primary skill levels listed in PrimarySkill order, keyed by primarySkillName.
JsonNode primarySkills(const std::vector<si32> & levels);

/// The stacks of an army: slot, creature key, name and count.
JsonNode army(const CCreatureSet & creatures);

/// An army of the callback's player, with the upgrades each stack is offered where it stands.
JsonNode armyWithUpgrades(const CCallback & cb, const CArmedInstance & armed);

/// A hero's artifact slot by name: "head", "feet", "mach1", "spellbook", ... or "backpack:N".
std::string slotName(const ArtifactPosition & slot);

/// An artifact type as its window shows it: key, name, the hero slots it fits, and its description.
JsonNode artifactType(const CArtifact & type);

/// A price: only the resources it takes.
JsonNode cost(const ResourceSet & amounts);

/// Amounts of every standard resource, and of a mod's resources when held.
JsonNode resourceAmounts(const ResourceSet & amounts);

/// What a market gives between resources: for each ordered pair of two resources, the lot given and the lot received.
JsonNode marketRates(const IMarket & market);

/// The artifacts a market sells (a Black Market, or a town's Artifact Merchant), as artifactType with a gold cost.
JsonNode artifactGoods(const IMarket & market);

/// One map object as the callback's player sees it.
JsonNode mapObject(const CCallback & cb, const CGObjectInstance & object);

/// What the callback's player owns: date, resources, income, heroes, towns and other owned objects.
JsonNode snapshot(const CCallback & cb);

/// The fixed data of the game: creatures, terrains, roads, movement and hiring settings.
JsonNode rules(const CCallback & cb);

/// Terrain, roads and land access of the explored tiles in an area, and the visitable objects there.
/// Throws RequestError on a bad area.
JsonNode mapArea(const CCallback & cb, const JsonNode & params);

/// The visible objects, and optionally the tiles, one of the player's heroes reaches within some turns.
/// Throws RequestError on a bad hero or turn count.
JsonNode reach(const CCallback & cb, const JsonNode & params);

/// The way one of the player's heroes would walk to a tile, with where each turn ends.
/// Throws RequestError on a bad hero or tile.
JsonNode route(const CCallback & cb, const JsonNode & params);
}
