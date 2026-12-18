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

class CBuilding;
class CCreatureSet;
class CGObjectInstance;
class CGTownInstance;
class IMarket;
class ResourceSet;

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

/// The stacks of an army: slot, creature key, name and count.
JsonNode army(const CCreatureSet & creatures);

/// A price: only the resources it takes.
JsonNode cost(const ResourceSet & amounts);

/// A rough strength: each creature's AI value times its count, summed. It leaves out the hero.
si64 strength(const CCreatureSet & creatures);

/// What a market gives between resources: for each ordered pair of two resources, the lot given and the lot received.
JsonNode marketRates(const IMarket & market);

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
/// turns, nearest first. Throws RequestError on a bad hero or turn count.
JsonNode reach(const CCallback & cb, const JsonNode & params);
}
