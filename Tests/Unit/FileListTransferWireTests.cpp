/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// FileListTransfer against a sender that does not follow the protocol: hand-made file messages from
// the peer a receiver allowed, on the simulated network.

#include <gtest/gtest.h>
#include <cstdint>
#include <string>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/file_list_node_context.h"
#include "mafianet/file_list_transfer.h"
#include "mafianet/file_list_transfer_cb_interface.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/string_compressor.h"

using namespace MafiaNet;

namespace file_list_transfer_wire_tests_detail
{
// Records what the plugin hands a download handler, and checks each chunk lies inside its file.
class RecordingHandler : public FileListTransferCBInterface
{
public:
	bool OnFile(OnFileStruct *onFileStruct) override
	{
		++files;
		lastFileLength = onFileStruct->byteLengthOfThisFile;
		return true;
	}

	void OnFileProgress(FileProgressStruct *fps) override
	{
		++progress;
		if (fps->iriDataChunk)
		{
			++chunks;
			if (static_cast<uint64_t>(fps->iriWriteOffset) + fps->dataChunkLength > fps->onFileStruct->byteLengthOfThisFile)
			{
				++chunksOutsideFile;
			}
			lastChunk.assign(fps->iriDataChunk, fps->iriDataChunk + fps->dataChunkLength);
		}
	}

	bool OnDownloadComplete(DownloadCompleteStruct *) override { return true; }

	int files = 0, progress = 0, chunks = 0, chunksOutsideFile = 0;
	unsigned int lastFileLength = 0;
	std::vector<char> lastChunk;
};

class FileListTransferWire : public ::testing::Test
{
protected:
	void SetUp() override
	{
		receiver = net.AddPeer(8, 8);
		sender = net.AddPeer(8, 8);
		ASSERT_NE(receiver, nullptr);
		ASSERT_NE(sender, nullptr);
		receiver->AttachPlugin(&transfer);
		ASSERT_TRUE(net.Connect(sender, receiver));
		setId = transfer.SetupReceive(&handler, false, net.AddressOf(sender));
		ASSERT_NE(setId, static_cast<unsigned short>(-1));
	}

	void TearDown() override
	{
		if (receiver)
		{
			receiver->DetachPlugin(&transfer);
		}
	}

	void Deliver(const BitStream &bs)
	{
		// A ping after the message tells when the receiver has processed it.
		ASSERT_NE(sender->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(receiver), false), 0u);
		BitStream marker;
		marker.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM));
		marker.Write(++markers);
		ASSERT_NE(sender->Send(&marker, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(receiver), false), 0u);
		const int wanted = markers;
		ASSERT_TRUE(net.RunUntil([&]
		                         {
			                         int seen = 0;
			                         for (const SimulatedNetwork::Message &m : net.Inbox(receiver)){
				                         if (m.id == ID_USER_PACKET_ENUM){
					                         ++seen;
}}
			                         return seen >= wanted; },
		                         5000));
	}

	void SendHeader(unsigned int fileCount, unsigned int totalLength)
	{
		BitStream bs;
		bs.Write(static_cast<MessageID>(ID_FILE_LIST_TRANSFER_HEADER));
		bs.Write(setId);
		bs.Write(true);
		bs.WriteCompressed(fileCount);
		bs.WriteCompressed(totalLength);
		Deliver(bs);
	}

	// The fields of a file message up to the file length, as FileListTransfer writes them.
	void WriteFileFields(BitStream &bs, MessageID id, unsigned int fileIndex, unsigned int fileLength)
	{
		FileListNodeContext context(0, 0, 0, 0);
		bs.Write(id);
		bs << context;
		bs.Write(setId);
		StringCompressor::Instance()->EncodeString("file.bin", 512, &bs);
		bs.WriteCompressed(fileIndex);
		bs.WriteCompressed(fileLength);
	}

	void WritePush(BitStream &bs, unsigned int fileIndex, unsigned int fileLength, unsigned int offset, unsigned int chunkLength, bool last,
	               const std::string &payload)
	{
		WriteFileFields(bs, ID_FILE_LIST_REFERENCE_PUSH, fileIndex, fileLength);
		bs.WriteCompressed(offset);
		bs.WriteCompressed(chunkLength);
		bs.Write(last);
		bs.AlignWriteToByteBoundary();
		bs.Write(payload.data(), static_cast<unsigned int>(payload.size()));
	}

	void SendPush(unsigned int fileIndex, unsigned int fileLength, unsigned int offset, unsigned int chunkLength, bool last, const std::string &payload)
	{
		BitStream bs;
		WritePush(bs, fileIndex, fileLength, offset, chunkLength, last, payload);
		Deliver(bs);
	}

	SimulatedNetwork net;
	RakPeer *receiver = nullptr;
	RakPeer *sender = nullptr;
	FileListTransfer transfer;
	RecordingHandler handler;
	unsigned short setId = 0;
	int markers = 0;
};
} // namespace file_list_transfer_wire_tests_detail

using namespace file_list_transfer_wire_tests_detail;

TEST_F(FileListTransferWire, PushedChunksInsideTheFileArrive)
{
	SendHeader(1, 8);
	SendPush(0, 8, 0, 4, false, "abcd");
	SendPush(0, 8, 4, 4, true, "efgh");

	EXPECT_EQ(handler.chunks, 2);
	EXPECT_EQ(handler.chunksOutsideFile, 0);
	EXPECT_EQ(handler.files, 1);
	EXPECT_EQ(std::string(handler.lastChunk.begin(), handler.lastChunk.end()), "efgh");
}

// The file says 10 bytes; the chunk claims bytes 8 to 14 of it.
TEST_F(FileListTransferWire, PushPastTheEndOfTheFileIsDropped)
{
	SendHeader(1, 10);
	SendPush(0, 10, 8, 6, false, "abcdef");

	EXPECT_EQ(handler.chunks, 0);
	EXPECT_EQ(handler.chunksOutsideFile, 0);
}

// The chunk claims more bytes than the message carries.
TEST_F(FileListTransferWire, PushLongerThanItsMessageIsDropped)
{
	SendHeader(1, 4096);
	SendPush(0, 4096, 0, 4096, false, "abcd");

	EXPECT_EQ(handler.chunks, 0);
}

// A later chunk cannot enlarge the file the first chunk declared.
TEST_F(FileListTransferWire, LaterPushCannotEnlargeTheFile)
{
	SendHeader(1, 8);
	SendPush(0, 8, 0, 4, false, "abcd");
	ASSERT_EQ(handler.chunks, 1);
	SendPush(0, 4096, 8, 8, false, "ijklmnop");

	EXPECT_EQ(handler.chunks, 1);
}

// The message ends before the offset and chunk length.
TEST_F(FileListTransferWire, TruncatedPushIsDropped)
{
	SendHeader(1, 8);
	BitStream bs;
	WriteFileFields(bs, ID_FILE_LIST_REFERENCE_PUSH, 0, 8);
	Deliver(bs);

	EXPECT_EQ(handler.progress, 0);
	EXPECT_EQ(handler.files, 0);
}

// ID_DOWNLOAD_PROGRESS is made locally by the reliability layer, but a peer can send one too. Its
// part length divides the file length.
TEST_F(FileListTransferWire, ProgressWithNoPartLengthIsDropped)
{
	SendHeader(1, 8);
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_DOWNLOAD_PROGRESS));
	const unsigned int partCount = 1, partTotal = 2, partLength = 0;
	bs.WriteBits(reinterpret_cast<const unsigned char *>(&partCount), 32, true);
	bs.WriteBits(reinterpret_cast<const unsigned char *>(&partTotal), 32, true);
	bs.WriteBits(reinterpret_cast<const unsigned char *>(&partLength), 32, true);
	WritePush(bs, 0, 8, 0, 4, false, "abcd");
	Deliver(bs);

	EXPECT_EQ(handler.progress, 0);
}

TEST_F(FileListTransferWire, WholeFileArrives)
{
	SendHeader(1, 4);
	BitStream bs;
	WriteFileFields(bs, ID_FILE_LIST_TRANSFER_FILE, 0, 4);
	bs.AlignWriteToByteBoundary();
	bs.Write("abcd", 4);
	Deliver(bs);

	EXPECT_EQ(handler.files, 1);
	EXPECT_EQ(handler.lastFileLength, 4u);
}

// The file says 4096 bytes and the message carries four.
TEST_F(FileListTransferWire, FileLongerThanItsMessageIsDropped)
{
	SendHeader(1, 4096);
	BitStream bs;
	WriteFileFields(bs, ID_FILE_LIST_TRANSFER_FILE, 0, 4096);
	bs.AlignWriteToByteBoundary();
	bs.Write("abcd", 4);
	Deliver(bs);

	EXPECT_EQ(handler.files, 0);
	EXPECT_EQ(handler.progress, 0);
}

// What follows is what a connected peer can send out of turn. None of it may stop a Debug build:
// each of these was a RakAssert.
TEST_F(FileListTransferWire, HeaderForASetNobodyIsReceivingIsDropped)
{
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_FILE_LIST_TRANSFER_HEADER));
	bs.Write(static_cast<unsigned short>(setId + 1));
	bs.Write(true);
	bs.WriteCompressed(static_cast<unsigned int>(1));
	bs.WriteCompressed(static_cast<unsigned int>(8));
	Deliver(bs);
	EXPECT_EQ(0, handler.files);
}

TEST_F(FileListTransferWire, ASecondHeaderIsTakenLikeTheFirst)
{
	SendHeader(1, 8);
	SendHeader(1, 8);
	BitStream bs;
	WriteFileFields(bs, ID_FILE_LIST_TRANSFER_FILE, 0, 8);
	bs.AlignWriteToByteBoundary();
	bs.Write("12345678", 8);
	Deliver(bs);
	EXPECT_EQ(1, handler.files);
}

// The header says how many files and bytes the set has, which every callback reports: a file that
// comes before it is not handed over with counts nobody set.
TEST_F(FileListTransferWire, AFileBeforeItsHeaderIsDropped)
{
	BitStream bs;
	WriteFileFields(bs, ID_FILE_LIST_TRANSFER_FILE, 0, 8);
	bs.AlignWriteToByteBoundary();
	bs.Write("12345678", 8);
	Deliver(bs);
	BitStream push;
	WritePush(push, 0, 8, 0, 8, true, "12345678");
	Deliver(push);

	EXPECT_EQ(0, handler.files);
	EXPECT_EQ(0, handler.progress);
}

TEST_F(FileListTransferWire, AFileMessageThatEndsInItsNameIsDropped)
{
	for (MessageID id : {static_cast<MessageID>(ID_FILE_LIST_TRANSFER_FILE), static_cast<MessageID>(ID_FILE_LIST_REFERENCE_PUSH)})
	{
		FileListNodeContext context(0, 0, 0, 0);
		BitStream bs;
		bs.Write(id);
		bs << context;
		bs.Write(setId);
		Deliver(bs);
	}
	EXPECT_EQ(0, handler.files);
	EXPECT_EQ(0, handler.chunks);
}

TEST_F(FileListTransferWire, AFileMessageThatEndsInItsContextIsDropped)
{
	BitStream bs;
	bs.Write(static_cast<MessageID>(ID_FILE_LIST_TRANSFER_FILE));
	bs.Write(static_cast<unsigned char>(0));
	Deliver(bs);
	EXPECT_EQ(0, handler.files);
}

TEST_F(FileListTransferWire, MessagesFromASystemTheSetIsNotForAreDropped)
{
	RakPeer *other = net.AddPeer(8, 8);
	ASSERT_NE(other, nullptr);
	ASSERT_TRUE(net.Connect(other, receiver));
	BitStream header;
	header.Write(static_cast<MessageID>(ID_FILE_LIST_TRANSFER_HEADER));
	header.Write(setId);
	header.Write(true);
	header.WriteCompressed(static_cast<unsigned int>(1));
	header.WriteCompressed(static_cast<unsigned int>(8));
	other->Send(&header, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(receiver), false);
	BitStream file;
	WriteFileFields(file, ID_FILE_LIST_TRANSFER_FILE, 0, 8);
	file.AlignWriteToByteBoundary();
	file.Write("12345678", 8);
	other->Send(&file, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(receiver), false);
	BitStream push;
	WritePush(push, 0, 8, 0, 8, true, "12345678");
	other->Send(&push, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(receiver), false);
	BitStream nothing;
	nothing.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM + 1));
	Deliver(nothing); // from the sender, behind the other system's messages in virtual time
	net.RunUntil([]
	             { return false; },
	             300);
	EXPECT_EQ(0, handler.files);
	EXPECT_EQ(0, handler.chunks);
}
