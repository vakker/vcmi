/*
 * BridgeSnapshot.cpp, part of the onemoreturn bridge for VCMI
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "BridgeSnapshot.h"

#include "../GameInstance.h"

#include "../../lib/CCreatureHandler.h"
#include "../../lib/ResourceSet.h"
#include "../../lib/entities/faction/CFaction.h"
#include "../../lib/entities/hero/CHero.h"
#include "../../lib/entities/hero/CHeroClass.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/mapObjects/CGTownInstance.h"
#include "../../lib/mapObjects/army/CStackInstance.h"
#include "../../lib/texts/ITranslator.h"

namespace bridge
{
namespace
{
JsonNode position(const int3 & pos)
{
	JsonNode node;
	node["x"].Integer() = pos.x;
	node["y"].Integer() = pos.y;
	node["z"].Integer() = pos.z;
	return node;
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

// Map and campaign texts resolve only through the client's translator.
std::string translated(const std::string & textID)
{
	return GAME->translator().translate(textID);
}

JsonNode hero(const CGHeroInstance & hero)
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
	node["army"] = army(hero);
	return node;
}

JsonNode town(const CGTownInstance & town)
{
	JsonNode node;
	node["id"].Integer() = town.id.getNum();
	node["name"].String() = translated(town.getNameTextID());
	node["faction"].String() = town.getFaction()->getJsonKey();
	node["position"] = position(town.visitablePos());
	node["buildings"].Integer() = town.getBuildings().size();
	node["army"] = army(town);
	return node;
}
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

JsonNode snapshot(const CCallback & cb)
{
	JsonNode node;
	node["color"].String() = cb.getPlayerID()->toString();
	node["date"] = date(cb);
	node["resources"] = resources(cb.getResourceAmount());

	JsonVector & heroes = node["heroes"].Vector();
	for(const CGHeroInstance * each : cb.getHeroesInfo())
		heroes.push_back(hero(*each));

	JsonVector & towns = node["towns"].Vector();
	for(const CGTownInstance * each : cb.getTownsInfo())
		towns.push_back(town(*each));

	return node;
}
}
