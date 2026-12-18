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

#include "BridgeSnapshot.h"

#include "../Client.h"

#include "../../lib/CThreadHelper.h"
#include "../../lib/StartInfo.h"
#include "../../lib/callback/CGameInterface.h"
#include "../../lib/constants/NumericConstants.h"
#include "../../lib/gameState/CGameState.h"
#include "../../lib/json/JsonFormatException.h"

#include <boost/asio.hpp>
#include <charconv>

namespace bridge
{
namespace
{
constexpr int PROTOCOL_VERSION = 1;
constexpr std::size_t MAX_REQUEST_BYTES = 1 << 20;
constexpr std::size_t MAX_QUEUED_LINES = 4096;

using boost::asio::ip::tcp;

/// A request that failed: a stable code for programs, a message for people.
struct RequestError
{
	std::string code;
	std::string message;
};

/// The game this client plays, as far as the bridge needs it.
struct Game
{
	CClient * client = nullptr;
	std::shared_ptr<CGameState> state;
	/// Colours a person plays in this client.
	std::set<PlayerColor> humans;
	/// Colours a connection may attach to: the human ones, or every colour
	/// this client plays when no person plays here. A coach never sees an
	/// opponent's view.
	std::set<PlayerColor> watched;
};

std::mutex gameMutex;
Game game; // guarded by gameMutex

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
			send(handle(line));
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

	void closeAfterWrites()
	{
		closing = true;
		if(output.empty())
			close();
	}

	JsonNode handle(const std::string & line)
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
		try
		{
			JsonNode reply;
			reply["id"] = id;
			reply["result"] = dispatch(constRequest["method"].String(), constRequest["params"]);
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
			return snapshotOfColor();
		throw RequestError{"unknown_method", "unknown method: " + method};
	}

	JsonNode hello()
	{
		JsonNode result;
		result["protocol"].Integer() = PROTOCOL_VERSION;
		result["vcmi"].String() = GameConstants::VCMI_VERSION;
		if(color)
			result["attached"].String() = color->toString();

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
			player["watchable"].Bool() = game.watched.count(playerColor) > 0;			players.push_back(player);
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

	JsonNode snapshotOfColor()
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
		return snapshot(cb);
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
					session->close();
		});
		work.reset();
		thread.join();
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
	uint16_t boundPort = 0;
	std::vector<std::weak_ptr<Session>> sessions;
	std::thread thread;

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
	if(stopping)
		stopping->stop();
}

bool enabled()
{
	std::scoped_lock lock(serverMutex);
	return server != nullptr;
}

void gameStarted(CClient & client)
{
	Game started{&client, client.gameStatePtr(), {}, {}};
	std::set<PlayerColor> local;
	for(const auto & [color, playerInterface] : client.playerint)
	{
		if(!color.isValidPlayer())
			continue;
		local.insert(color);
		if(playerInterface->human)
			started.humans.insert(color);
	}
	started.watched = started.humans.empty() ? local : started.humans;
	{
		std::scoped_lock lock(gameMutex);
		game = std::move(started);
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
	broadcast(event("game_ended"), std::nullopt);
}

void turnStarted(CClient & client, const PlayerColor & color)
{
	if(!enabled())
		return;
	auto state = client.gameStatePtr();
	{
		std::scoped_lock lock(gameMutex);
		// A replay swaps a throw-away state into the client and plays recorded packs
		// through it on the "replay" thread: those are past turns, not new ones.
		if(state != game.state || !game.watched.count(color))
			return;
	}
	// On the network thread, the only writer of the live state: no lock needed.
	// (While a replay runs, the network thread is held before it applies anything.)
	CCallback cb(state, color, &client);
	JsonNode message = event("turn_started");
	message["color"].String() = color.toString();
	message["snapshot"] = snapshot(cb);
	broadcast(std::move(message), color);
}
}
