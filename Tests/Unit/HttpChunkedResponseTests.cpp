/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// HTTPConnection2's parsing of a chunked response, which is whatever the HTTP server sent, in
// segments TCP cuts anywhere. Segments are copied to the heap at their exact length so ASan sees a
// read past them. Part of MafiaNetExtras.

#if defined(MAFIANET_TESTS_HAVE_EXTRAS)

#include <gtest/gtest.h>
#include <cstring>
#include <memory>
#include <string>

#include "mafianet/http_connection2.h"

using namespace MafiaNet;

namespace http_chunked_response_tests_detail
{
static const char *const kHeader = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";

// Feeds one segment: its bytes on the heap, nothing after them.
static bool Feed(detail::ChunkedBody &state, const std::string &text, std::string &body)
{
	auto segment = std::make_unique<char[]>(text.size());
	memcpy(segment.get(), text.data(), text.size());
	return detail::ReadChunkedBody(state, segment.get(), text.size(), body);
}

// An HTTPConnection2 with a request already sent to \a server, fed what the server answers.
class SentRequest : public HTTPConnection2
{
public:
	SentRequest()
	{
		EXPECT_TRUE(server.FromString("10.0.0.1|80"));
		Request *request = new Request; // owned by the connection
		request->hostCompletedAddress = server;
		request->contentLength = -1;
		request->contentOffset = 0;
		request->chunked = false;
		request->userData = nullptr;
		sentRequests.push_back(request);
	}

	void Receive(const std::string &text)
	{
		// As TCPInterface hands it over: the bytes and one terminator.
		auto segment = std::make_unique<unsigned char[]>(text.size() + 1);
		memcpy(segment.get(), text.c_str(), text.size() + 1);
		Packet packet;
		packet.systemAddress = server;
		packet.data = segment.get();
		packet.length = static_cast<unsigned int>(text.size());
		packet.bitSize = packet.length * 8;
		OnReceive(&packet);
	}

	// The body of the response, if there is one.
	bool Response(std::string &body)
	{
		std::string sent, host, received;
		SystemAddress from;
		ptrdiff_t offset = 0;
		if (!GetResponse(sent, host, received, from, offset))
		{
			return false;
		}
		body = offset < 0 ? std::string() : received.substr(static_cast<size_t>(offset));
		return true;
	}

	SystemAddress server;
};
} // namespace http_chunked_response_tests_detail

using namespace http_chunked_response_tests_detail;

TEST(HttpChunkedResponse, WholeBodyInOneSegmentIsRead)
{
	detail::ChunkedBody state;
	std::string body;

	EXPECT_TRUE(Feed(state, std::string(kHeader) + "5\r\nhello\r\n0\r\n\r\n", body));

	EXPECT_EQ(body, "hello");
}

TEST(HttpChunkedResponse, SeveralChunksAreJoined)
{
	detail::ChunkedBody state;
	std::string body;

	EXPECT_TRUE(Feed(state, std::string(kHeader) + "5\r\nhello\r\nA\r\n, world!!!\r\n0\r\n\r\n", body));

	EXPECT_EQ(body, "hello, world!!!");
}

// The header says chunked and ends in a later segment: there is no body yet, and no end.
TEST(HttpChunkedResponse, HeaderThatEndsInALaterSegmentIsWaitedFor)
{
	detail::ChunkedBody state;
	std::string body;

	EXPECT_FALSE(Feed(state, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n", body));
	EXPECT_TRUE(body.empty());
	EXPECT_TRUE(Feed(state, "\r\n5\r\nhello\r\n0\r\n\r\n", body));

	EXPECT_EQ(body, "hello");
}

// A segment that ends inside a chunk-size line: the size was kept and its line end taken for data.
TEST(HttpChunkedResponse, ChunkSizeLineCutInTwoIsReadAsOne)
{
	detail::ChunkedBody state;
	std::string body;

	EXPECT_FALSE(Feed(state, std::string(kHeader) + "4\r", body));
	EXPECT_TRUE(Feed(state, "\nWiki\r\n0\r\n\r\n", body));

	EXPECT_EQ(body, "Wiki");
}

// Wherever TCP cuts the response, the body is the same.
TEST(HttpChunkedResponse, ResponseCutAnywhereReadsTheSameBody)
{
	const std::string response = std::string(kHeader) + "4\r\nWiki\r\n1d\r\npedia in\r\n\r\nchunks, and more.\r\n0\r\n\r\n";
	const std::string expected = "Wikipedia in\r\n\r\nchunks, and more.";
	const size_t end = response.size() - 2; // the last size line ends the body: what follows it is not needed
	for (size_t cut = 1; cut < end; ++cut)
	{
		detail::ChunkedBody state;
		std::string body;
		EXPECT_FALSE(Feed(state, response.substr(0, cut), body)) << "cut at " << cut;
		EXPECT_TRUE(Feed(state, response.substr(cut), body)) << "cut at " << cut;
		EXPECT_EQ(body, expected) << "cut at " << cut;
	}
}

TEST(HttpChunkedResponse, ResponseOneByteAtATimeReadsTheSameBody)
{
	const std::string response = std::string(kHeader) + "4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n";
	detail::ChunkedBody state;
	std::string body;
	bool done = false;
	for (size_t i = 0; i < response.size() && !done; ++i)
	{
		done = Feed(state, response.substr(i, 1), body);
	}

	EXPECT_TRUE(done);
	EXPECT_EQ(body, "Wikipedia");
}

// A chunk size no response has: nothing is allocated for it, and what arrives is read.
TEST(HttpChunkedResponse, HugeChunkSizeReadsWhatTheSegmentHolds)
{
	detail::ChunkedBody state;
	std::string body;

	EXPECT_FALSE(Feed(state, std::string(kHeader) + "5\r\nhello\r\nffffffff\r\nabc", body));

	EXPECT_EQ(body, "helloabc");
}

// A line that is not a chunk size ends the body, as a size of zero does.
TEST(HttpChunkedResponse, LineThatIsNotAChunkSizeEndsTheBody)
{
	detail::ChunkedBody state;
	std::string body;

	EXPECT_TRUE(Feed(state, std::string(kHeader) + "5\r\nhello\r\nzz\r\nabc", body));

	EXPECT_EQ(body, "hello");
}

// A size line is a few bytes. One that never ends is not kept, segment after segment, while the
// request waits for its line end: past any size a chunk-size line has, it ends the body.
TEST(HttpChunkedResponse, ChunkSizeLineThatNeverEndsEndsTheBody)
{
	detail::ChunkedBody state;
	std::string body;
	bool done = Feed(state, std::string(kHeader) + "5\r\nhello\r\nz", body);
	for (int i = 0; i < 64 && !done; ++i)
	{
		done = Feed(state, std::string(64, 'z'), body);
	}

	EXPECT_TRUE(done);
	EXPECT_EQ(body, "hello");
	EXPECT_LE(state.pending.capacity(), 4096u);
}

// A size line with a chunk extension, cut in two, is still below that.
TEST(HttpChunkedResponse, ChunkSizeLineWithAnExtensionIsRead)
{
	detail::ChunkedBody state;
	std::string body;

	EXPECT_FALSE(Feed(state, std::string(kHeader) + "5;name=" + std::string(200, 'v'), body));
	EXPECT_TRUE(Feed(state, std::string(200, 'v') + "\r\nhello\r\n0\r\n\r\n", body));

	EXPECT_EQ(body, "hello");
}

// The same through the plugin: a response whose header was cut was completed, empty, right there.
TEST(HttpChunkedResponse, ResponseWithItsHeaderCutIsNotCompletedEarly)
{
	SentRequest connection;
	std::string body;

	connection.Receive("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n");
	EXPECT_FALSE(connection.HasResponse());
	connection.Receive("\r\n5\r\nhel");
	EXPECT_FALSE(connection.HasResponse());
	connection.Receive("lo\r\n0\r\n\r\n");

	ASSERT_TRUE(connection.Response(body));
	EXPECT_EQ(body, "hello");
}

// And one cut inside a chunk-size line had the line end read as the first bytes of the chunk.
TEST(HttpChunkedResponse, ResponseCutInAChunkSizeLineHasTheSameBody)
{
	SentRequest connection;
	std::string body;

	connection.Receive(std::string(kHeader) + "4\r");
	EXPECT_FALSE(connection.HasResponse());
	connection.Receive("\nWiki\r\n0\r\n\r\n");

	ASSERT_TRUE(connection.Response(body));
	EXPECT_EQ(body, "Wiki");
}

// "Transfer-Encoding: chunked" cut between two segments is still the header saying so.
TEST(HttpChunkedResponse, HeaderLineCutInTwoStillSaysChunked)
{
	SentRequest connection;
	std::string body;

	connection.Receive("HTTP/1.1 200 OK\r\nTransfer-Enc");
	connection.Receive("oding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n");

	ASSERT_TRUE(connection.Response(body));
	EXPECT_EQ(body, "hello");
}

// Only the header says how the body is encoded: the same words in a body mean nothing.
TEST(HttpChunkedResponse, BodyThatMentionsChunkedIsNotChunked)
{
	SentRequest connection;
	std::string body;
	const std::string text = "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n";

	connection.Receive("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(text.size()) + "\r\n\r\n");
	EXPECT_FALSE(connection.HasResponse());
	connection.Receive(text);

	ASSERT_TRUE(connection.Response(body));
	EXPECT_EQ(body, text);
}

#endif // MAFIANET_TESTS_HAVE_EXTRAS
