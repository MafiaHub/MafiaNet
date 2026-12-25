/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// TelnetTransport's per-connection line state, driven without a TCP connection: the characters and
// the connection events are what a remote user decides. Part of MafiaNetExtras.

#if defined(MAFIANET_TESTS_HAVE_EXTRAS)

#include <gtest/gtest.h>
#include <cstring>
#include <memory>
#include <string>

#include "mafianet/telnet_transport.h"
#include "mafianet/transport_interface.h"
#include "mafianet/types.h"

using namespace MafiaNet;

namespace telnet_transport_line_tests_detail
{
// Opens the line state to the tests.
class OpenTelnet : public TelnetTransport
{
public:
	using TelnetTransport::AddClient;
	using TelnetTransport::RemoveClient;
	using TelnetTransport::TelnetClient;

	size_t Clients() const { return remoteClients.size(); }

	bool Type(TelnetClient &client, const std::string &text)
	{
		bool gotLine = false;
		for (char c : text)
		{
			gotLine = ReassembleLine(&client, static_cast<unsigned char>(c));
		}
		return gotLine;
	}

	// A client as AddClient makes one, with every byte of its buffers set, as reused memory is.
	static std::unique_ptr<TelnetClient> DirtyClient()
	{
		auto client = std::make_unique<TelnetClient>();
		memset(client->textInput, 'x', sizeof(client->textInput));
		memset(client->lastSentTextInput, 'y', sizeof(client->lastSentTextInput));
		client->cursorPosition = 0;
		return client;
	}
};
} // namespace telnet_transport_line_tests_detail

using namespace telnet_transport_line_tests_detail;

TEST(TelnetTransportLine, LineIsReassembled)
{
	OpenTelnet telnet;
	auto client = OpenTelnet::DirtyClient();

	EXPECT_FALSE(telnet.Type(*client, "help"));
	EXPECT_TRUE(telnet.Type(*client, "\n"));
	EXPECT_STREQ(client->textInput, "help");
}

// A line as long as the buffer wrote its terminator into the next member.
TEST(TelnetTransportLine, LineLongerThanTheBufferIsCutToFit)
{
	OpenTelnet telnet;
	auto client = OpenTelnet::DirtyClient();

	EXPECT_TRUE(telnet.Type(*client, std::string(2 * REMOTE_MAX_TEXT_INPUT, 'a') + "\n"));

	EXPECT_EQ(strnlen(client->textInput, REMOTE_MAX_TEXT_INPUT), static_cast<size_t>(REMOTE_MAX_TEXT_INPUT - 1));
	EXPECT_EQ(client->lastSentTextInput[0], 'y');
}

// The up-arrow handling walks the text to its terminator before any newline arrived.
TEST(TelnetTransportLine, UnfinishedLineIsTerminated)
{
	OpenTelnet telnet;
	auto client = OpenTelnet::DirtyClient();

	telnet.Type(*client, "ab\n");
	telnet.Type(*client, "abcdef");

	EXPECT_EQ(strnlen(client->textInput, REMOTE_MAX_TEXT_INPUT), 6u);
}

// A connection that closes and opens again from the same address before the close is seen was
// listed twice and freed once.
TEST(TelnetTransportLine, AddressThatConnectsTwiceIsListedOnce)
{
	OpenTelnet telnet;
	SystemAddress address;
	ASSERT_TRUE(address.FromString("10.0.0.9|1000"));

	telnet.AddClient(address);
	telnet.AddClient(address);
	EXPECT_EQ(telnet.Clients(), 1u);

	telnet.RemoveClient(address);
	EXPECT_EQ(telnet.Clients(), 0u);
}

#endif // MAFIANET_TESTS_HAVE_EXTRAS
