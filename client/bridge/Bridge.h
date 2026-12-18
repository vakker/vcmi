/*
 * Bridge.h, part of the onemoreturn bridge for VCMI
 *
 * A JSON Lines port on 127.0.0.1 that lets a program watch a player's game.
 * See docs/bridge-design.md in onemoreturn-homm3 for the protocol and threads.
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../../lib/constants/EntityIdentifiers.h"

class CClient;

namespace bridge
{
/// Open the port on 127.0.0.1. Port 0 picks a free one.
/// Returns the port it listens on, or 0 when it could not open one.
uint16_t start(uint16_t port);

/// Close the port and every connection. Safe to call when not started.
void stop();

/// True while the port is open.
bool enabled();

/// The client calls this once its player interfaces exist.
void gameStarted(CClient & client);

/// The client calls this before it throws the game state away.
void gameEnded();

/// The client calls this on the network thread when a player's turn starts.
void turnStarted(CClient & client, const PlayerColor & color);
}
