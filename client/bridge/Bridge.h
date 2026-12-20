/*
 * Bridge.h, part of the onemoreturn bridge for VCMI
 *
 * A JSON Lines port on 127.0.0.1 that lets a program watch a player's game.
 * See docs/bridge-protocol.md and docs/bridge-design.md in onemoreturn-homm3
 * for the protocol and the threads.
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../../lib/constants/EntityIdentifiers.h"
#include "../../lib/json/JsonNode.h"

class CClient;
struct BattleResult;
struct BattleSpellCast;
struct BattleStart;
struct HeroLevelUp;
struct PlayerEndsGame;
struct SetObjectProperty;
struct TryMoveHero;

namespace bridge
{
/// Open the port on 127.0.0.1. Port 0 picks a free one.
/// Returns the port it listens on, or 0 when it could not open one.
uint16_t start(uint16_t port);

/// Tell every connection the game is over if one is on, send what is queued
/// (waiting at most a second), then close the port and every connection.
/// Safe to call when not started.
void stop();

/// True while the port is open.
bool enabled();

/// True when the command line gave this colour to the bridge AI and the port is open.
bool playsColor(const PlayerColor & color);

/// True when the command line allows the cheat method (vcmiclient --bridge-cheats), for sandbox probes.
bool cheatsAllowed();

/// What viewer saw of an enemy hero of this type in battle: the day of the last battle, his primary skills and
/// mana limit then, and every spell he was seen casting. Nothing when viewer never fought him. Any thread; takes
/// only the memory's own lock.
std::optional<JsonNode> seenInBattleJson(const PlayerColor & viewer, const HeroTypeID & hero);

/// Send an event to the connections attached to color. Any thread.
void send(JsonNode message, const PlayerColor & color);

/// The client calls this once its player interfaces exist.
void gameStarted(CClient & client);

/// The client calls this before it throws the game state away.
void gameEnded();

// Game hooks. The client calls each on the network thread, from its packet
// handlers, where the game state is stable.

/// A player's turn starts (after the packet is applied).
void turnStarted(CClient & client, const PlayerColor & color);

/// A player's turn ends (after the packet is applied).
void turnEnded(CClient & client, const PlayerColor & color);

/// A message from the server, usually a complaint about a request.
void serverMessage(const std::string & text);

/// A hero stepped (after the packet is applied).
void heroMoved(CClient & client, const TryMoveHero & pack);

/// An object's property changes (before the packet is applied): keeps the owner before an owner change.
void ownerChanging(CClient & client, const SetObjectProperty & pack);

/// An object's property changes (after the packet is applied): tells the old and the new owner of an owner change.
void ownerChanged(CClient & client, const SetObjectProperty & pack);

/// A battle starts (before the packet is applied: the battle is in the packet).
void battleStarted(CClient & client, const BattleStart & pack);

/// A battle ends (before the packet is applied: the battle still exists).
void battleEnded(CClient & client, const BattleResult & pack);

/// A spell is cast in a battle (after the packet is applied): keeps the spells each side's hero casts.
void battleSpellCast(CClient & client, const BattleSpellCast & pack);

/// A hero gained a level and its player must pick a skill (after the packet is applied).
void heroLevelUp(CClient & client, const HeroLevelUp & pack);

/// A player won or lost (before the client reacts to it).
void playerEndsGame(CClient & client, const PlayerEndsGame & pack);
}
