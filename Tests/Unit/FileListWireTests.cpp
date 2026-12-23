/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// FileList read from a stream a peer wrote, and compared with names a peer sent.

#include <gtest/gtest.h>
#include <string>

#include "mafianet/bit_stream.h"
#include "mafianet/file_list.h"
#include "mafianet/file_list_node_context.h"
#include "mafianet/string_compressor.h"

using namespace MafiaNet;

namespace file_list_wire_tests_detail
{
// The compressor is a counted singleton that a peer normally keeps alive.
struct CompressorRef
{
	CompressorRef() { StringCompressor::AddReference(); }
	~CompressorRef() { StringCompressor::RemoveReference(); }
};

// One entry as FileList::Serialize writes it, up to and including the data length.
static void WriteEntryWithData(BitStream &bs, const char *name, unsigned int dataLength)
{
	bs.WriteCompressed(static_cast<unsigned char>(0));
	bs.WriteCompressed(static_cast<uint32_t>(0));
	bs.WriteCompressed(static_cast<uint32_t>(0));
	StringCompressor::Instance()->EncodeString(name, 512, &bs);
	bs.Write(true);
	bs.WriteCompressed(dataLength);
}
}
using namespace file_list_wire_tests_detail;

TEST(FileListWire, SerializedListReadsBack)
{
	CompressorRef compressor;
	FileList written;
	written.AddFile("a.bin", "a.bin", "abcd", 4, 4, FileListNodeContext(0, 0, 0, 0));
	written.AddFile("b.bin", "b.bin", nullptr, 0, 9, FileListNodeContext(0, 0, 0, 0));
	BitStream bs;
	written.Serialize(&bs);

	FileList read;
	ASSERT_TRUE(read.Deserialize(&bs));
	ASSERT_EQ(read.fileList.size(), 2u);
	EXPECT_EQ(read.fileList[0].filename, "a.bin");
	EXPECT_EQ(read.fileList[0].dataLengthBytes, 4u);
	EXPECT_EQ(std::string(read.fileList[0].data, 4), "abcd");
	EXPECT_EQ(read.fileList[1].fileLengthBytes, 9u);
}

// The entry says a megabyte of data and the stream holds one more bit, which would read as "the file
// is as long as its data".
TEST(FileListWire, DataLongerThanTheStreamIsRefused)
{
	CompressorRef compressor;
	BitStream bs;
	bs.WriteCompressed(static_cast<uint32_t>(1));
	WriteEntryWithData(bs, "a.bin", 1000000);
	bs.Write(true);

	FileList read;
	EXPECT_FALSE(read.Deserialize(&bs));
	EXPECT_TRUE(read.fileList.empty());
}

TEST(FileListWire, ListThatEndsEarlyIsRefused)
{
	CompressorRef compressor;
	BitStream bs;
	bs.WriteCompressed(static_cast<uint32_t>(3));
	WriteEntryWithData(bs, "a.bin", 4);
	bs.Write("abcd", 4);
	bs.Write(true);

	FileList read;
	EXPECT_FALSE(read.Deserialize(&bs));
	EXPECT_TRUE(read.fileList.empty());
}
