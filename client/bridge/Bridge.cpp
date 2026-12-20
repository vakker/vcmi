/*
 * Bridge.cpp, part of the onemoreturn bridge for VCMI
 *
 * Threads: the port runs on its own thread with its own io_context. The
 * network thread only builds event messages and posts them here; it never
 * waits on the port. Reads take the game-state lock shared, and only for as
 * long as one snapshot takes.
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "Bridge.h"

#include "BridgeAI.h"
#include "BridgeSnapshot.h"

#include "../Client.h"
#include "../GameInstance.h"

#include "../../lib/CConfigHandler.h"
#include "../../lib/CCreatureHandler.h"
#include "../../lib/CSkillHandler.h"
#include "../../lib/CThreadHelper.h"
#include "../../lib/StartInfo.h"
#include "../../lib/battle/BattleInfo.h"
#include "../../lib/callback/CGameInterface.h"
#include "../../lib/constants/NumericConstants.h"
#include "../../lib/gameState/CGameState.h"
#include "../../lib/gameState/InfoAboutArmy.h"
#include "../../lib/json/JsonFormatException.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/networkPacks/PacksForClient.h"
#include "../../lib/networkPacks/PacksForClientBattle.h"
#include "../../lib/spells/CSpellHandler.h"
#include "../../lib/texts/ITranslator.h"

#include <boost/asio.hpp>
#include <charconv>

namespace bridge
{
namespace
{
constexpr int PROTOCOL_VERSION = 4;
constexpr std::size_t MAX_REQUEST_BYTES = 1 << 20;
constexpr std::size_t MAX_QUEUED_LINES = 4096;
/// On stop, how often and how many times to check that queued lines went out.
constexpr auto STOP_CHECK_INTERVAL = std::chrono::milliseconds(20);
constexpr int STOP_CHECKS = 50;

using boost::asio::ip::tcp;

/// The game this client plays, as far as the bridge needs it.
struct Game
{
	CClient * client = nullptr;
	std::shared_ptr<CGameState> state;
	/// Colours a person plays in this client.
	std::set<PlayerColor> humans;
	/// Colours a connection may attach to: the human ones (or every colour
	/// this client plays when no person plays here), and the bridge AI's.
	/// A coach never sees an opponent's view.
	std::set<PlayerColor> watched;
	/// The colours the bridge AI plays.
	std::map<PlayerColor, std::shared_ptr<BridgeAI>> ais;
};

/// The methods that act for a bridge colour. They run on its worker thread and reply when done.
const std::set<std::string> ACTIONS = {
	"answer", "move_hero", "end_turn", "build", "recruit", "recruit_hero",
	"move_stack", "upgrade", "swap_garrison", "dismiss_hero", "trade",
	"buy_artifact", "move_artifact", "cast_spell", "cheat",
};

std::mutex gameMutex;
Game game; // guarded by gameMutex

/// What a player saw of an enemy hero in battle, in the battle window and its log.
struct SeenInBattle
{
	int day = 0;
	std::vector<si32> primary;
	int manaMax = 0;
	std::set<SpellID> spells; ///< Every spell he was seen casting, over all battles.
};

/// Guards seenInBattle. A leaf lock: snapshots take it under gameMutex and CGameState::mutex, so it is taken
/// last and nothing is called while it is held.
std::mutex seenMutex;
/// By the colour that saw it, then by hero type: a beaten hero hired again keeps his skills.
std::map<PlayerColor, std::map<HeroTypeID, SeenInBattle>> seenInBattle; // guarded by seenMutex

/// VCMI's own writer still breaks large nodes over several lines, and one
/// message must be one line, so the bridge writes JSON itself.
void writeString(std::string & out, const std::string & text)
{
	out += '"';
	for(const char c : text)
	{
		switch(c)
		{
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if(static_cast<unsigned char>(c) < 0x20)
				{
					std::array<char, 8> escaped{};
					std::snprintf(escaped.data(), escaped.size(), "\\u%04x", static_cast<unsigned>(c));
					out += escaped.data();
				}
				else
					out += c;
		}
	}
	out += '"';
}

void writeValue(std::string & out, const JsonNode & node)
{
	switch(node.getType())
	{
		case JsonNode::JsonType::DATA_NULL:
			out += "null";
			break;
		case JsonNode::JsonType::DATA_BOOL:
			out += node.Bool() ? "true" : "false";
			break;
		case JsonNode::JsonType::DATA_INTEGER:
			out += std::to_string(node.Integer());
			break;
		case JsonNode::JsonType::DATA_FLOAT:
		{
			const double value = node.Float();
			if(!std::isfinite(value))
			{
				out += "null";
				break;
			}
			std::array<char, 32> digits{};
			const auto written = std::to_chars(digits.data(), digits.data() + digits.size(), value);
			out.append(digits.data(), written.ptr);
			break;
		}
		case JsonNode::JsonType::DATA_STRING:
			writeString(out, node.String());
			break;
		case JsonNode::JsonType::DATA_VECTOR:
		{
			out += '[';
			bool first = true;
			for(const JsonNode & item : node.Vector())
			{
				if(!first)
					out += ',';
				first = false;
				writeValue(out, item);
			}
			out += ']';
			break;
		}
		case JsonNode::JsonType::DATA_STRUCT:
		{
			out += '{';
			bool first = true;
			for(const auto & [key, value] : node.Struct())
			{
				if(!first)
					out += ',';
				first = false;
				writeString(out, key);
				out += ':';
				writeValue(out, value);
			}
			out += '}';
			break;
		}
	}
}

std::string toLine(const JsonNode & node)
{
	std::string out;
	writeValue(out, node);
	out += '\n';
	return out;
}

JsonNode event(const std::string & name)
{
	JsonNode node;
	node["event"].String() = name;
	return node;
}

JsonNode errorReply(const JsonNode & id, const RequestError & error)
{
	JsonNode node;
	node["id"] = id;
	node["error"]["code"].String() = error.code;
	node["error"]["message"].String() = error.message;
	return node;
}

std::optional<PlayerColor> parseColor(const std::string & name)
{
	for(const PlayerColor & color : PlayerColor::ALL_PLAYERS())
		if(color.toString() == name)
			return color;
	return std::nullopt;
}

class Session;

/// Send message to session on the port's thread, if both are still open. Any thread.
void deliver(const std::weak_ptr<Session> & session, JsonNode message);

/// One connection. Lives on the port's thread only.
class Session : public std::enable_shared_from_this<Session>
{
public:
	explicit Session(tcp::socket socket)
		: socket(std::move(socket))
	{
	}

	/// The player this connection watches, once it has attached.
	std::optional<PlayerColor> color;

	void start()
	{
		readNext();
	}

	void send(const JsonNode & message)
	{
		if(!socket.is_open() || closing)
			return;
		if(output.size() >= MAX_QUEUED_LINES)
		{
			logGlobal->warn("Bridge: a client stopped reading, closing its connection");
			close();
			return;
		}
		output.push_back(toLine(message));
		if(output.size() == 1)
			writeNext();
	}

	void close()
	{
		boost::system::error_code ignored;
		socket.shutdown(tcp::socket::shutdown_both, ignored);
		socket.close(ignored);
	}

	/// Send what is queued, take nothing new, then close.
	void closeAfterWrites()
	{
		closing = true;
		if(output.empty())
			close();
	}

	bool isOpen() const
	{
		return socket.is_open();
	}

private:
	tcp::socket socket;
	boost::asio::streambuf input{MAX_REQUEST_BYTES};
	std::deque<std::string> output;
	bool closing = false;

	void readNext()
	{
		boost::asio::async_read_until(socket, input, '\n', [self = shared_from_this()](const boost::system::error_code & ec, std::size_t size)
		{
			self->onRead(ec, size);
		});
	}

	void onRead(const boost::system::error_code & ec, std::size_t size)
	{
		if(ec == boost::asio::error::not_found)
		{
			send(errorReply(JsonNode(), {"request_too_large", "a request line is over 1 MiB"}));
			closeAfterWrites();
			return;
		}
		if(ec)
			return; // closed: the session ends with its last handler

		std::string line(boost::asio::buffers_begin(input.data()), boost::asio::buffers_begin(input.data()) + size);
		input.consume(size);
		while(!line.empty() && (line.back() == '\n' || line.back() == '\r'))
			line.pop_back();
		if(!line.empty())
		{
			if(auto reply = handle(line))
				send(*reply);
		}
		readNext();
	}

	void writeNext()
	{
		boost::asio::async_write(socket, boost::asio::buffer(output.front()), [self = shared_from_this()](const boost::system::error_code & ec, std::size_t)
		{
			if(ec)
				return;
			self->output.pop_front();
			if(!self->output.empty())
				self->writeNext();
			else if(self->closing)
				self->close();
		});
	}

	/// The reply, or nothing when an action will reply once it is over.
	std::optional<JsonNode> handle(const std::string & line)
	{
		JsonNode request;
		try
		{
			JsonParsingSettings parsing;
			parsing.mode = JsonParsingSettings::JsonFormatMode::JSON;
			parsing.strict = true;
			request = JsonNode(line.data(), line.size(), parsing, "bridge request");
		}
		catch(const std::exception & e)
		{
			return errorReply(JsonNode(), {"parse_error", e.what()});
		}

		const JsonNode & constRequest = request;
		if(!constRequest.isStruct() || !constRequest["method"].isString())
			return errorReply(JsonNode(), {"bad_request", "a request is an object with a string \"method\""});

		const JsonNode & id = constRequest["id"];
		const std::string & method = constRequest["method"].String();
		try
		{
			if(ACTIONS.count(method))
			{
				act(id, method, constRequest["params"]);
				return std::nullopt;
			}
			JsonNode reply;
			reply["id"] = id;
			reply["result"] = dispatch(method, constRequest["params"]);
			return reply;
		}
		catch(const RequestError & error)
		{
			return errorReply(id, error);
		}
		catch(const std::exception & e)
		{
			return errorReply(id, {"internal_error", e.what()});
		}
	}

	JsonNode dispatch(const std::string & method, const JsonNode & params)
	{
		if(method == "hello")
			return hello();
		if(method == "attach")
			return attach(params);
		if(method == "snapshot")
			return withView([](const CCallback & cb) { return snapshot(cb); });
		if(method == "map")
			return withView([&params](const CCallback & cb) { return mapArea(cb, params); });
		if(method == "reach")
			return withView([&params](const CCallback & cb) { return reach(cb, params); });
		if(method == "route")
			return withView([&params](const CCallback & cb) { return route(cb, params); });
		if(method == "queries")
		{
			// bridgeAI() takes gameMutex, which withView holds while it reads.
			const std::shared_ptr<BridgeAI> ai = bridgeAI();
			return withView([&ai](const CCallback & cb)
			{
				JsonNode result;
				result["queries"] = ai->openQuestions(cb);
				return result;
			});
		}
		throw RequestError{"unknown_method", "unknown method: " + method};
	}

	/// Queue an action with the attached colour's bridge AI, which replies when it is over.
	void act(const JsonNode & id, const std::string & method, const JsonNode & params)
	{
		bridgeAI()->submit(method, params, [session = weak_from_this(), id](const JsonNode & result, const std::optional<RequestError> & error)
		{
			if(error)
			{
				deliver(session, errorReply(id, *error));
				return;
			}
			JsonNode reply;
			reply["id"] = id;
			reply["result"] = result;
			deliver(session, std::move(reply));
		});
	}

	std::shared_ptr<BridgeAI> bridgeAI()
	{
		if(!color)
			throw RequestError{"not_attached", "call attach first"};
		std::scoped_lock lock(gameMutex);
		if(!game.state)
			throw RequestError{"no_game", "no game is in progress"};
		auto found = game.ais.find(*color);
		if(found == game.ais.end())
			throw RequestError{"not_bridge", color->toString() + " is not played by the bridge AI (vcmiclient --bridge-ai " + color->toString() + ")"};
		return found->second;
	}

	JsonNode hello()
	{
		JsonNode result;
		result["protocol"].Integer() = PROTOCOL_VERSION;
		result["vcmi"].String() = GameConstants::VCMI_VERSION;
		if(color)
			result["attached"].String() = color->toString();
		if(cheatsAllowed())
			result["cheats"].Bool() = true;

		std::scoped_lock lock(gameMutex);
		result["game"].Bool() = game.state != nullptr;
		JsonVector & players = result["players"].Vector();
		if(!game.state)
			return result;

		std::shared_lock stateLock(CGameState::mutex);
		for(const auto & [playerColor, playerSettings] : game.state->getStartInfo()->playerInfos)
		{
			JsonNode player;
			player["color"].String() = playerColor.toString();
			player["human"].Bool() = game.humans.count(playerColor) > 0;
			player["bridge"].Bool() = game.ais.count(playerColor) > 0;
			player["watchable"].Bool() = game.watched.count(playerColor) > 0;
			players.push_back(player);
		}
		return result;
	}

	JsonNode attach(const JsonNode & params)
	{
		if(!params["color"].isString())
			throw RequestError{"bad_request", "attach needs params.color, such as \"red\""};
		auto wanted = parseColor(params["color"].String());
		if(!wanted)
			throw RequestError{"bad_color", "no such player color: " + params["color"].String()};

		std::scoped_lock lock(gameMutex);
		if(!game.state)
			throw RequestError{"no_game", "no game is in progress"};
		if(!game.watched.count(*wanted))
			throw RequestError{"bad_color", wanted->toString() + " is not a player this connection may watch; see hello"};

		color = wanted;
		JsonNode result;
		result["attached"].String() = color->toString();
		return result;
	}

	/// Run read on the attached player's view, with the game state held still.
	template<typename Read>
	JsonNode withView(const Read & read)
	{
		if(!color)
			throw RequestError{"not_attached", "call attach first"};

		std::scoped_lock lock(gameMutex);
		if(!game.state)
			throw RequestError{"no_game", "no game is in progress"};
		if(!game.watched.count(*color))
			throw RequestError{"bad_color", color->toString() + " is not a player this connection may watch in this game"};

		std::shared_lock stateLock(CGameState::mutex);
		CCallback cb(game.state, *color, game.client);
		return read(cb);
	}
};

class Server
{
public:
	explicit Server(uint16_t requestedPort)
		: work(boost::asio::make_work_guard(io))
		, acceptor(io)
	{
		tcp::endpoint endpoint(boost::asio::ip::make_address("127.0.0.1"), requestedPort);
		acceptor.open(endpoint.protocol());
		acceptor.set_option(tcp::acceptor::reuse_address(true));
		acceptor.bind(endpoint);
		acceptor.listen();
		boundPort = acceptor.local_endpoint().port();
		acceptNext();
		thread = std::thread([this]()
		{
			run();
		});
	}

	~Server()
	{
		stop();
	}

	uint16_t port() const
	{
		return boundPort;
	}

	/// Let every connection send what is queued, then close it and the port.
	/// A connection that does not read is closed after about a second.
	void stop()
	{
		if(!thread.joinable())
			return;
		boost::asio::post(io, [this]()
		{
			boost::system::error_code ignored;
			acceptor.close(ignored);
			for(auto & weak : sessions)
				if(auto session = weak.lock())
					session->closeAfterWrites();
			waitForSessions(STOP_CHECKS);
		});
		work.reset();
		thread.join();
	}

	/// Run task on the port's thread. Any thread.
	void post(std::function<void()> task)
	{
		boost::asio::post(io, std::move(task));
	}

	/// Send to the sessions attached to color, or to all of them. Any thread.
	void broadcast(JsonNode message, std::optional<PlayerColor> color)
	{
		boost::asio::post(io, [this, message = std::move(message), color]()
		{
			std::erase_if(sessions, [](const auto & weak) { return weak.expired(); });
			for(auto & weak : sessions)
				if(auto session = weak.lock(); session && (!color || session->color == color))
					session->send(message);
		});
	}

private:
	boost::asio::io_context io;
	boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work;
	tcp::acceptor acceptor;
	boost::asio::steady_timer stopTimer{io};
	uint16_t boundPort = 0;
	std::vector<std::weak_ptr<Session>> sessions;
	std::thread thread;

	/// The io_context runs out of work, and stop() returns, once no session
	/// is open and this timer is no longer armed.
	void waitForSessions(int checksLeft)
	{
		std::erase_if(sessions, [](const auto & weak)
		{
			auto session = weak.lock();
			return !session || !session->isOpen();
		});
		if(sessions.empty())
			return;
		if(checksLeft == 0)
		{
			for(auto & weak : sessions)
				if(auto session = weak.lock())
					session->close();
			return;
		}
		stopTimer.expires_after(STOP_CHECK_INTERVAL);
		stopTimer.async_wait([this, checksLeft](const boost::system::error_code &)
		{
			waitForSessions(checksLeft - 1);
		});
	}

	void run()
	{
		setThreadName("bridge");
		for(;;)
		{
			try
			{
				io.run();
				return;
			}
			catch(const std::exception & e)
			{
				logGlobal->error("Bridge: %s", e.what());
			}
		}
	}

	void acceptNext()
	{
		acceptor.async_accept([this](const boost::system::error_code & ec, tcp::socket socket)
		{
			if(ec == boost::asio::error::operation_aborted)
				return;
			if(ec)
				logGlobal->warn("Bridge: accept failed: %s", ec.message());
			else
			{
				auto session = std::make_shared<Session>(std::move(socket));
				std::erase_if(sessions, [](const auto & weak) { return weak.expired(); });
				sessions.push_back(session);
				session->start();
			}
			acceptNext();
		});
	}
};

std::mutex serverMutex;
std::unique_ptr<Server> server; // guarded by serverMutex

void broadcast(JsonNode message, std::optional<PlayerColor> color)
{
	std::scoped_lock lock(serverMutex);
	if(server)
		server->broadcast(std::move(message), color);
}

void deliver(const std::weak_ptr<Session> & session, JsonNode message)
{
	std::scoped_lock lock(serverMutex);
	if(!server)
		return;
	server->post([session, message = std::move(message)]()
	{
		if(auto open = session.lock())
			open->send(message);
	});
}
}

uint16_t start(uint16_t port)
{
	std::scoped_lock lock(serverMutex);
	if(server)
		return server->port();
	try
	{
		server = std::make_unique<Server>(port);
		logGlobal->info("Bridge: listening on 127.0.0.1:%d", server->port());
		return server->port();
	}
	catch(const std::exception & e)
	{
		logGlobal->error("Bridge: cannot listen on 127.0.0.1:%d: %s", port, e.what());
		return 0;
	}
}

void stop()
{
	std::unique_ptr<Server> stopping;
	{
		std::scoped_lock lock(serverMutex);
		stopping = std::move(server);
	}
	if(!stopping)
		return;
	bool gameOn = false;
	{
		std::scoped_lock lock(gameMutex);
		gameOn = game.state != nullptr;
	}
	// VCMI stops the bridge before it ends the game, so say it here.
	if(gameOn)
	{
		JsonNode message = event("game_ended");
		message["reason"].String() = "client_exit";
		stopping->broadcast(std::move(message), std::nullopt);
	}
	stopping->stop();
}

bool enabled()
{
	std::scoped_lock lock(serverMutex);
	return server != nullptr;
}

bool playsColor(const PlayerColor & color)
{
	if(!settings["session"]["bridge"]["ai"][color.toString()].Bool())
		return false;
	if(enabled())
		return true;
	logGlobal->error("Bridge: %s was given to the bridge AI, but the bridge port is not open; VCMI's AI plays it", color.toString());
	return false;
}

bool cheatsAllowed()
{
	return settings["session"]["bridge"]["cheats"].Bool();
}

std::optional<JsonNode> seenInBattleJson(const PlayerColor & viewer, const HeroTypeID & hero)
{
	SeenInBattle seen;
	{
		std::scoped_lock lock(seenMutex);
		const auto byViewer = seenInBattle.find(viewer);
		if(byViewer == seenInBattle.end())
			return std::nullopt;
		const auto found = byViewer->second.find(hero);
		if(found == byViewer->second.end())
			return std::nullopt;
		seen = found->second;
	}
	JsonNode node;
	node["day"].Integer() = seen.day;
	node["primary"] = primarySkills(seen.primary);
	node["mana_max"].Integer() = seen.manaMax;
	JsonVector & spells = node["spells"].Vector();
	for(const SpellID & id : seen.spells)
	{
		JsonNode entry;
		entry["spell"].String() = id.toSpell()->getJsonKey();
		entry["name"].String() = id.toSpell()->getNameTranslated();
		spells.push_back(entry);
	}
	return node;
}

void send(JsonNode message, const PlayerColor & color)
{
	broadcast(std::move(message), color);
}

void gameStarted(CClient & client)
{
	Game started{&client, client.gameStatePtr(), {}, {}, {}};
	std::set<PlayerColor> local;
	for(const auto & [color, playerInterface] : client.playerint)
	{
		if(!color.isValidPlayer())
			continue;
		local.insert(color);
		if(playerInterface->human)
			started.humans.insert(color);
		if(auto ai = std::dynamic_pointer_cast<BridgeAI>(playerInterface))
			started.ais[color] = ai;
	}
	started.watched = started.humans.empty() ? local : started.humans;
	for(const auto & [color, ai] : started.ais)
		started.watched.insert(color);
	{
		std::scoped_lock lock(gameMutex);
		game = std::move(started);
	}
	// A loaded save starts with nothing remembered, like a new game.
	{
		std::scoped_lock lock(seenMutex);
		seenInBattle.clear();
	}
	broadcast(event("game_started"), std::nullopt);
}

void gameEnded()
{
	{
		std::scoped_lock lock(gameMutex);
		if(!game.state)
			return;
		game = Game{};
	}
	JsonNode message = event("game_ended");
	message["reason"].String() = "ended";
	broadcast(std::move(message), std::nullopt);
}

// The hooks below run on the network thread, the only writer of the live
// state, so they read it without a lock. While a replay runs, the network
// thread is held before it applies anything.

namespace
{
/// The colours connections may watch, when the client plays the live game.
/// Nothing when the port is closed or no game is on, and nothing during a
/// replay, which swaps a throw-away state into the client and plays recorded
/// packets through it on the "replay" thread: those are past turns.
std::optional<std::set<PlayerColor>> liveWatched(CClient & client)
{
	if(!enabled())
		return std::nullopt;
	auto state = client.gameStatePtr();
	std::scoped_lock lock(gameMutex);
	if(!game.state || state != game.state)
		return std::nullopt;
	return game.watched;
}

std::string heroName(const CGHeroInstance & hero)
{
	return GAME->translator().translate(hero.getNameTextID());
}

/// Send to the connections watching either side of a battle.
void sendToSides(const JsonNode & message, const BattleInfo & battle, const std::set<PlayerColor> & watched)
{
	for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		const PlayerColor color = battle.getSide(side).color;
		if(watched.count(color))
			broadcast(message, color);
	}
}

bool watchesASide(const BattleInfo & battle, const std::set<PlayerColor> & watched)
{
	return watched.count(battle.getSide(BattleSide::ATTACKER).color) || watched.count(battle.getSide(BattleSide::DEFENDER).color);
}

const char * sideName(BattleSide side)
{
	return side == BattleSide::ATTACKER ? "attacker" : "defender";
}

BattleSide otherSide(BattleSide side)
{
	return side == BattleSide::ATTACKER ? BattleSide::DEFENDER : BattleSide::ATTACKER;
}

/// Spells each side's hero cast in each battle, from battleSpellCast until battleEnded (both on the network thread).
std::map<std::pair<BattleID, BattleSide>, std::vector<SpellID>> spellsCast;

/// A watched colour fighting a battle against an enemy hero.
struct Fought
{
	PlayerColor viewer;
	const CGHeroInstance * enemy;
	BattleSide enemySide;
};

std::vector<Fought> enemyHeroesFought(CClient & client, const BattleInfo & battle, const std::set<PlayerColor> & watched)
{
	std::vector<Fought> fought;
	for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		const PlayerColor viewer = battle.getSide(side).color;
		const BattleSide enemySide = otherSide(side);
		const CGHeroInstance * enemy = battle.getSideHero(enemySide);
		if(watched.count(viewer) && enemy && client.gameState().getPlayerRelations(viewer, battle.getSide(enemySide).color) == PlayerRelations::ENEMIES)
			fought.push_back({viewer, enemy, enemySide});
	}
	return fought;
}
}

void turnStarted(CClient & client, const PlayerColor & color)
{
	auto watched = liveWatched(client);
	if(!watched || !watched->count(color))
		return;
	CCallback cb(client.gameStatePtr(), color, &client);
	JsonNode message = event("turn_started");
	message["color"].String() = color.toString();
	message["snapshot"] = snapshot(cb);
	broadcast(std::move(message), color);
}

void turnEnded(CClient & client, const PlayerColor & color)
{
	auto watched = liveWatched(client);
	if(!watched || !watched->count(color))
		return;
	JsonNode message = event("turn_ended");
	message["color"].String() = color.toString();
	broadcast(std::move(message), color);
}

void serverMessage(const std::string & text)
{
	std::vector<std::shared_ptr<BridgeAI>> ais;
	{
		std::scoped_lock lock(gameMutex);
		for(const auto & [color, ai] : game.ais)
			ais.push_back(ai);
	}
	for(const auto & ai : ais)
		ai->serverMessage(text);
}

void heroMoved(CClient & client, const TryMoveHero & pack)
{
	std::string kind;
	switch(pack.result)
	{
		case TryMoveHero::SUCCESS: kind = "move"; break;
		case TryMoveHero::TELEPORTATION: kind = "teleport"; break;
		case TryMoveHero::EMBARK: kind = "embark"; break;
		case TryMoveHero::DISEMBARK: kind = "disembark"; break;
		default: return; // the hero did not change tiles
	}
	auto watched = liveWatched(client);
	if(!watched)
		return;
	const CGHeroInstance * hero = client.gameState().getHero(pack.id);
	if(!hero || !watched->count(hero->getOwner()))
		return;

	JsonNode message = event("hero_moved");
	message["color"].String() = hero->getOwner().toString();
	message["hero"].Integer() = hero->id.getNum();
	message["name"].String() = heroName(*hero);
	// The packet holds anchor positions; the snapshot gives the visit position.
	message["from"] = position(hero->convertToVisitablePos(pack.start));
	message["to"] = position(hero->convertToVisitablePos(pack.end));
	message["kind"].String() = kind;
	message["movement"].Integer() = pack.movePoints;
	broadcast(std::move(message), hero->getOwner());
}

namespace
{
/// Owners before a change, from ownerChanging until ownerChanged (both on the network thread).
std::map<ObjectInstanceID, PlayerColor> previousOwners;
}

void ownerChanging(CClient & client, const SetObjectProperty & pack)
{
	if(pack.what != ObjProperty::OWNER || !liveWatched(client))
		return;
	if(const CGObjectInstance * object = client.gameState().getObjInstance(pack.id))
		previousOwners[pack.id] = object->getOwner();
}

void ownerChanged(CClient & client, const SetObjectProperty & pack)
{
	if(pack.what != ObjProperty::OWNER)
		return;
	const auto previous = previousOwners.find(pack.id);
	if(previous == previousOwners.end())
		return;
	const PlayerColor from = previous->second;
	previousOwners.erase(previous);
	auto watched = liveWatched(client);
	const CGObjectInstance * object = client.gameState().getObjInstance(pack.id);
	if(!watched || !object || object->getOwner() == from)
		return;

	for(const PlayerColor & color : {from, object->getOwner()})
	{
		if(!color.isValidPlayer() || !watched->count(color))
			continue;
		CCallback cb(client.gameStatePtr(), color, &client);
		JsonNode message = event("owner_changed");
		message["color"].String() = color.toString();
		message["object"] = mapObject(cb, *object);
		message["from"].String() = colorName(from);
		message["to"].String() = colorName(object->getOwner());
		broadcast(std::move(message), color);
	}
}

void battleStarted(CClient & client, const BattleStart & pack)
{
	auto watched = liveWatched(client);
	if(!watched || !pack.info || !watchesASide(*pack.info, *watched))
		return;
	const BattleInfo & battle = *pack.info;

	JsonNode message = event("battle_started");
	message["battle"].Integer() = pack.battleID.getNum();
	message["position"] = position(battle.tile);
	for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		spellsCast.erase({pack.battleID, side});
		JsonNode & entry = message[sideName(side)];
		entry["color"].String() = colorName(battle.getSide(side).color);
		if(const CGHeroInstance * hero = battle.getSideHero(side))
		{
			entry["hero"].Integer() = hero->id.getNum();
			entry["name"].String() = heroName(*hero);
			// What the battle window shows both sides (CBattleInfoEssentials::battleGetHeroInfo gives INBATTLE for either).
			const InfoAboutHero seen(hero, InfoAboutHero::EInfoLevel::INBATTLE);
			entry["primary"] = primarySkills(seen.details->primskills);
			entry["mana"].Integer() = seen.details->mana;
			entry["mana_max"].Integer() = seen.details->manaLimit;
			entry["morale"].Integer() = seen.details->morale;
			entry["luck"].Integer() = seen.details->luck;
		}
		if(const CArmedInstance * armedInstance = battle.getSideArmy(side))
			entry["army"] = army(*armedInstance);
	}

	// Each watched side notes the enemy hero's stats, replacing older ones.
	const int day = client.gameState().getCalendar().getCurrentDay();
	std::vector<std::tuple<PlayerColor, HeroTypeID, InfoAboutHero>> notes;
	for(const Fought & each : enemyHeroesFought(client, battle, *watched))
		notes.emplace_back(each.viewer, each.enemy->getHeroTypeID(), InfoAboutHero(each.enemy, InfoAboutHero::EInfoLevel::INBATTLE));
	{
		std::scoped_lock lock(seenMutex);
		for(const auto & [viewer, heroType, seen] : notes)
		{
			SeenInBattle & note = seenInBattle[viewer][heroType];
			note.day = day;
			note.primary = seen.details->primskills;
			note.manaMax = seen.details->manaLimit;
		}
	}
	sendToSides(message, battle, *watched);
}

void battleEnded(CClient & client, const BattleResult & pack)
{
	std::map<BattleSide, std::vector<SpellID>> cast;
	for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		const auto found = spellsCast.find({pack.battleID, side});
		if(found == spellsCast.end())
			continue;
		cast[side] = found->second;
		spellsCast.erase(found);
	}
	auto watched = liveWatched(client);
	if(!watched)
		return;
	const BattleInfo * battle = client.gameState().getBattle(pack.battleID);
	if(!battle || !watchesASide(*battle, *watched))
		return;

	// Each watched side adds the spells the enemy hero cast to what it remembers of him.
	std::vector<std::tuple<PlayerColor, HeroTypeID, std::vector<SpellID>>> notes;
	for(const Fought & each : enemyHeroesFought(client, *battle, *watched))
		if(cast.count(each.enemySide))
			notes.emplace_back(each.viewer, each.enemy->getHeroTypeID(), cast.at(each.enemySide));
	{
		std::scoped_lock lock(seenMutex);
		for(const auto & [viewer, heroType, spells] : notes)
			seenInBattle[viewer][heroType].spells.insert(spells.begin(), spells.end());
	}

	JsonNode message = event("battle_ended");
	message["battle"].Integer() = pack.battleID.getNum();
	switch(pack.result)
	{
		case EBattleResult::ESCAPE: message["result"].String() = "escape"; break;
		case EBattleResult::SURRENDER: message["result"].String() = "surrender"; break;
		default: message["result"].String() = "normal"; break;
	}
	if(pack.winner == BattleSide::ATTACKER || pack.winner == BattleSide::DEFENDER)
		message["winner"].String() = sideName(pack.winner);
	else
		message["winner"].String() = "draw";

	for(const BattleSide side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		JsonNode & entry = message[sideName(side)];
		entry["color"].String() = colorName(battle->getSide(side).color);
		if(const CGHeroInstance * hero = battle->getSideHero(side))
		{
			entry["hero"].Integer() = hero->id.getNum();
			entry["name"].String() = heroName(*hero);
			// The battle log shows both sides each spell a hero casts.
			JsonVector & spells = entry["spells_cast"].Vector();
			if(cast.count(side))
			{
				for(const SpellID & id : cast.at(side))
				{
					JsonNode spell;
					spell["spell"].String() = id.toSpell()->getJsonKey();
					spell["name"].String() = id.toSpell()->getNameTranslated();
					spells.push_back(spell);
				}
			}
			// A beaten hero leaves the map (both in a draw): with its army, or alone when it fled or surrendered.
			if(side != pack.winner)
			{
				switch(pack.result)
				{
					case EBattleResult::ESCAPE: entry["hero_result"].String() = "fled"; break;
					case EBattleResult::SURRENDER: entry["hero_result"].String() = "surrendered"; break;
					default: entry["hero_result"].String() = "lost"; break;
				}
			}
		}
		JsonVector & casualties = entry["casualties"].Vector();
		for(const auto & [creatureID, count] : pack.casualties[side])
		{
			const CCreature * creature = creatureID.toCreature();
			JsonNode loss;
			loss["creature"].String() = creature->getJsonKey();
			loss["name"].String() = creature->getNamePluralTranslated();
			loss["count"].Integer() = count;
			casualties.push_back(loss);
		}
		// Only the winner gains experience; the server fills the loser's number too, but it is never given.
		if(side == pack.winner)
			entry["experience"].Integer() = pack.exp[side];
	}
	sendToSides(message, *battle, *watched);
}

void battleSpellCast(CClient & client, const BattleSpellCast & pack)
{
	if(!pack.castByHero || (pack.side != BattleSide::ATTACKER && pack.side != BattleSide::DEFENDER))
		return;
	auto watched = liveWatched(client);
	const BattleInfo * battle = client.gameState().getBattle(pack.battleID);
	if(!watched || !battle || !watchesASide(*battle, *watched))
		return;
	std::vector<SpellID> & cast = spellsCast[{pack.battleID, pack.side}];
	if(!vstd::contains(cast, pack.spellID))
		cast.push_back(pack.spellID);
}

void heroLevelUp(CClient & client, const HeroLevelUp & pack)
{
	auto watched = liveWatched(client);
	if(!watched || !watched->count(pack.player))
		return;
	const CGHeroInstance * hero = client.gameState().getHero(pack.heroId);
	if(!hero)
		return;

	JsonNode message = event("level_up");
	message["color"].String() = pack.player.toString();
	message["hero"].Integer() = hero->id.getNum();
	message["name"].String() = heroName(*hero);
	message["level"].Integer() = hero->level;
	message["primary"].String() = primarySkillName(pack.primskill);
	JsonVector & offered = message["offered"].Vector();
	for(const SecondarySkill & skill : pack.skills)
	{
		JsonNode entry;
		entry["skill"].String() = skill.toSkill()->getJsonKey();
		entry["name"].String() = skill.toSkill()->getNameTranslated();
		entry["level"].Integer() = hero->getSecSkillLevel(skill) + 1;
		offered.push_back(entry);
	}
	broadcast(std::move(message), pack.player);
}

void playerEndsGame(CClient & client, const PlayerEndsGame & pack)
{
	if(!liveWatched(client))
		return;
	// Everyone sees in the game who won and who was beaten.
	JsonNode message = event("game_over");
	message["color"].String() = pack.player.toString();
	message["victory"].Bool() = pack.victoryLossCheckResult.victory();
	// Neither a victory nor a loss when the game was stopped, as at the harness's day cap
	message["loss"].Bool() = pack.victoryLossCheckResult.loss();
	broadcast(std::move(message), std::nullopt);
}
}
