/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// The remote console against text a connected peer sends, over RakNetTransport2 on the simulated
// network. Part of MafiaNetExtras.

#if defined(MAFIANET_TESTS_HAVE_EXTRAS)

#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/command_parser_interface.h"
#include "mafianet/console_server.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/transport2.h"
#include "mafianet/transport_interface.h"

using namespace MafiaNet;

namespace console_server_wire_tests_detail
{
// A parser with one command, "note", that records what it was called with.
class NoteParser : public CommandParserInterface
{
public:
	NoteParser() { RegisterCommand(VARIABLE_NUMBER_OF_PARAMETERS, "note", "Records its parameters"); }

	bool OnCommand(const char *, unsigned numParameters, char **parameterList, TransportInterface *, const SystemAddress &, const char *originalString) override
	{
		parameters.clear();
		for (unsigned i = 0; i < numParameters; i++)
		{
			parameters.push_back(parameterList[i]);
		}
		original = originalString;
		++calls;
		return true;
	}

	const char *GetName(void) const override { return "Notes"; }

	void SendHelp(TransportInterface *, const SystemAddress &) override {}

	int calls = 0;
	std::vector<std::string> parameters;
	std::string original;
};

class ConsoleServerWire : public ::testing::Test
{
protected:
	void SetUp() override
	{
		server = net.AddPeer(8, 8);
		client = net.AddPeer(8, 8);
		ASSERT_NE(server, nullptr);
		ASSERT_NE(client, nullptr);
		server->AttachPlugin(&transport);
		console.AddCommandParser(&parser);
		console.SetTransportProvider(&transport, 0);
		ASSERT_TRUE(net.Connect(client, server));
	}

	void TearDown() override
	{
		if (server)
		{
			server->DetachPlugin(&transport);
		}
	}

	// Sends the text as ID_TRANSPORT_STRING, without a terminator, and lets the console process it.
	void SendText(const std::string &text)
	{
		BitStream bs;
		bs.Write(static_cast<MessageID>(ID_TRANSPORT_STRING));
		bs.Write(text.data(), static_cast<unsigned int>(text.size()));
		ASSERT_NE(client->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(server), false), 0u);
		for (int i = 0; i < 50; i++)
		{
			net.Step();
			console.Update();
		}
	}

	SimulatedNetwork net;
	RakPeer *server = nullptr;
	RakPeer *client = nullptr;
	RakNetTransport2 transport;
	NoteParser parser;
	ConsoleServer console;
};
} // namespace console_server_wire_tests_detail

using namespace console_server_wire_tests_detail;

TEST_F(ConsoleServerWire, CommandReachesItsParser)
{
	SendText("note one two");

	ASSERT_EQ(parser.calls, 1);
	EXPECT_EQ(parser.parameters, (std::vector<std::string>{"one", "two"}));
	EXPECT_EQ(parser.original, "note one two");
}

// The console copied a line into a REMOTE_MAX_TEXT_INPUT buffer on the stack whatever its length.
TEST_F(ConsoleServerWire, LineLongerThanTheInputBufferIsDropped)
{
	SendText("note " + std::string(4 * REMOTE_MAX_TEXT_INPUT, 'a'));
	EXPECT_EQ(parser.calls, 0);

	SendText("note after");
	EXPECT_EQ(parser.calls, 1);
}

TEST_F(ConsoleServerWire, LineOfExactlyTheInputBufferIsDropped)
{
	SendText("note " + std::string(REMOTE_MAX_TEXT_INPUT - 5, 'a'));

	EXPECT_EQ(parser.calls, 0);
}

// More parameters than the console's list holds: the list is filled, and nothing is written after it.
TEST(ConsoleStringParsing, ParameterListIsNotWrittenPastItsLength)
{
	char text[] = "a b c d e f";
	char sentinel = 0;
	char *list[5] = {nullptr, nullptr, nullptr, nullptr, &sentinel};
	unsigned count = 0;

	CommandParserInterface::ParseConsoleString(text, ' ', '"', &count, list, 4);

	EXPECT_EQ(count, 4u);
	EXPECT_STREQ(list[3], "d");
	EXPECT_EQ(list[4], &sentinel);
}

TEST(ConsoleStringParsing, ShortParameterListIsTerminated)
{
	char text[] = "a b";
	char sentinel = 0;
	char *list[5] = {&sentinel, &sentinel, &sentinel, &sentinel, &sentinel};
	unsigned count = 0;

	CommandParserInterface::ParseConsoleString(text, ' ', '"', &count, list, 4);

	EXPECT_EQ(count, 2u);
	EXPECT_EQ(list[2], nullptr);
}

#endif // MAFIANET_TESTS_HAVE_EXTRAS
