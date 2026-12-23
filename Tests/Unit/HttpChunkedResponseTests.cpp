/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// HTTPConnection2's parsing of a chunked response, which is whatever the HTTP server sent. Segments
// are copied to the heap at their exact length so ASan sees a read past them. Part of MafiaNetExtras.

#if defined(MAFIANET_TESTS_HAVE_EXTRAS)

#include <gtest/gtest.h>
#include <cstring>
#include <memory>
#include <string>

#include "mafianet/http_connection2.h"

using namespace MafiaNet;

namespace http_chunked_response_tests_detail
{
// A segment as TCPInterface hands it over: its bytes and one terminator, nothing after.
static std::unique_ptr<char[]> Segment(const std::string &text)
{
	auto segment = std::make_unique<char[]>(text.size() + 1);
	memcpy(segment.get(), text.c_str(), text.size() + 1);
	return segment;
}
static const char *const kHeader = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
}
using namespace http_chunked_response_tests_detail;

TEST(HttpChunkedResponse, WholeBodyInTheFirstSegmentIsRead)
{
	auto segment = Segment(std::string(kHeader) + "5\r\nhello\r\n0\r\n\r\n");
	size_t chunkSize = 99, bytesRead = 99;
	std::string body;

	EXPECT_TRUE(detail::ReadFirstChunkBlock(chunkSize, bytesRead, segment.get(), body));

	EXPECT_EQ(body, "hello");
	EXPECT_EQ(chunkSize, 0u);
}

TEST(HttpChunkedResponse, BodyContinuesInALaterSegment)
{
	auto first = Segment(std::string(kHeader) + "a\r\nhello");
	auto second = Segment("world\r\n0\r\n\r\n");
	size_t chunkSize = 0, bytesRead = 0;
	std::string body;

	EXPECT_TRUE(detail::ReadFirstChunkBlock(chunkSize, bytesRead, first.get(), body));
	EXPECT_EQ(chunkSize, 10u);
	detail::ReadChunkBlock(chunkSize, bytesRead, second.get(), body);

	EXPECT_EQ(body, "helloworld");
	EXPECT_EQ(chunkSize, 0u);
}

// "Transfer-Encoding: chunked" with the end of the header in a later segment, or never.
TEST(HttpChunkedResponse, FirstSegmentWithoutTheEndOfTheHeaderIsRefused)
{
	auto segment = Segment("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n");
	size_t chunkSize = 99, bytesRead = 99;
	std::string body;

	EXPECT_FALSE(detail::ReadFirstChunkBlock(chunkSize, bytesRead, segment.get(), body));

	EXPECT_EQ(chunkSize, 0u);
	EXPECT_TRUE(body.empty());
}

// The segment ends right after a chunk size: the two bytes of its line end were skipped unseen.
TEST(HttpChunkedResponse, FirstSegmentThatEndsAfterAChunkSizeStopsThere)
{
	auto segment = Segment(std::string(kHeader) + "1f");
	size_t chunkSize = 0, bytesRead = 0;
	std::string body;

	EXPECT_TRUE(detail::ReadFirstChunkBlock(chunkSize, bytesRead, segment.get(), body));

	EXPECT_TRUE(body.empty());
}

TEST(HttpChunkedResponse, LaterSegmentThatEndsAfterAChunkSizeStopsThere)
{
	auto segment = Segment("hello\r\n1f");
	size_t chunkSize = 5, bytesRead = 0;
	std::string body;

	detail::ReadChunkBlock(chunkSize, bytesRead, segment.get(), body);

	EXPECT_EQ(body, "hello");
}

// A chunk size no response has: it is not a reason to stop the process in Debug.
TEST(HttpChunkedResponse, HugeChunkSizeReadsWhatTheSegmentHolds)
{
	auto segment = Segment(std::string(kHeader) + "5\r\nhello\r\nffffffff\r\nabc");
	size_t chunkSize = 0, bytesRead = 0;
	std::string body;

	EXPECT_TRUE(detail::ReadFirstChunkBlock(chunkSize, bytesRead, segment.get(), body));

	EXPECT_EQ(body, "helloabc");
}

#endif // MAFIANET_TESTS_HAVE_EXTRAS
