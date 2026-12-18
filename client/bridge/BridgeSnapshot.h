/*
 * BridgeSnapshot.h, part of the onemoreturn bridge for VCMI
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../../lib/callback/CCallback.h"
#include "../../lib/json/JsonNode.h"

namespace bridge
{
/// The calendar: day counts from 1, plus week, month and day of the week.
JsonNode date(const CCallback & cb);

/// What the callback's player owns: date, resources, heroes and towns.
/// The caller makes sure the game state does not change meanwhile.
JsonNode snapshot(const CCallback & cb);
}
