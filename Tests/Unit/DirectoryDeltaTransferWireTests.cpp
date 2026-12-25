/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// DirectoryDeltaTransfer against a peer that does not follow the protocol, on the simulated network.
// Downloads write below a temporary directory.

#include <gtest/gtest.h>
#include <filesystem>
#include <string>

#include "SimulatedNetwork.h"

#include "mafianet/bit_stream.h"
#include "mafianet/directory_delta_transfer.h"
#include "mafianet/file_list.h"
#include "mafianet/file_list_node_context.h"
#include "mafianet/file_list_transfer.h"
#include "mafianet/file_list_transfer_cb_interface.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/string_compressor.h"

using namespace MafiaNet;

namespace directory_delta_transfer_wire_tests_detail
{
class QuietHandler : public FileListTransferCBInterface
{
public:
	bool OnFile(OnFileStruct *) override { return true; }

	void OnFileProgress(FileProgressStruct *) override {}

	bool OnDownloadComplete(DownloadCompleteStruct *) override { return true; }
};

// A downloader and a host that sends what the test tells it to.
class DirectoryDeltaTransferWire : public ::testing::Test
{
protected:
	void SetUp() override
	{
		// One directory per test: ctest runs them in parallel.
		root = std::filesystem::temp_directory_path() /
		       (std::string("mafianet_ddt_wire_") + ::testing::UnitTest::GetInstance()->current_test_info()->name());
		std::filesystem::remove_all(root);
		std::filesystem::create_directories(root / "app");

		downloader = net.AddPeer(8, 8);
		host = net.AddPeer(8, 8);
		ASSERT_NE(downloader, nullptr);
		ASSERT_NE(host, nullptr);
		downloader->AttachPlugin(&transfer);
		downloader->AttachPlugin(&delta);
		delta.SetFileListTransferPlugin(&transfer);
		delta.SetApplicationDirectory((root / "app").string().c_str());
		ASSERT_TRUE(net.Connect(downloader, host));
	}

	void TearDown() override
	{
		if (downloader)
		{
			downloader->DetachPlugin(&delta);
			downloader->DetachPlugin(&transfer);
		}
		std::filesystem::remove_all(root);
	}

	void Deliver(const BitStream &bs)
	{
		ASSERT_NE(host->Send(&bs, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(downloader), false), 0u);
		BitStream marker;
		marker.Write(static_cast<MessageID>(ID_USER_PACKET_ENUM));
		ASSERT_NE(host->Send(&marker, Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(downloader), false), 0u);
		const int wanted = ++markers;
		ASSERT_TRUE(net.RunUntil([&]
		                         {
			                         int seen = 0;
			                         for (const SimulatedNetwork::Message &m : net.Inbox(downloader)){
				                         if (m.id == ID_USER_PACKET_ENUM){
					                         ++seen;
}}
			                         return seen >= wanted; },
		                         5000));
	}

	// The host answers a download of "sub" with one four-byte file of that name.
	void HostSendsFile(const char *name)
	{
		const unsigned short setId = delta.DownloadFromSubdirectory("sub", "dl", true, net.AddressOf(host), &handler, Priority::High, 0, nullptr);

		BitStream header;
		header.Write(static_cast<MessageID>(ID_FILE_LIST_TRANSFER_HEADER));
		header.Write(setId);
		header.Write(true);
		header.WriteCompressed(1u);
		header.WriteCompressed(4u);
		Deliver(header);

		BitStream file;
		FileListNodeContext context(0, 0, 0, 0);
		file.Write(static_cast<MessageID>(ID_FILE_LIST_TRANSFER_FILE));
		file << context;
		file.Write(setId);
		StringCompressor::Instance()->EncodeString(name, 512, &file);
		file.WriteCompressed(0u);
		file.WriteCompressed(4u);
		file.AlignWriteToByteBoundary();
		file.Write("abcd", 4);
		Deliver(file);
	}

	std::filesystem::path root;
	SimulatedNetwork net;
	RakPeer *downloader = nullptr;
	RakPeer *host = nullptr;
	FileListTransfer transfer;
	DirectoryDeltaTransfer delta;
	QuietHandler handler;
	int markers = 0;
};
} // namespace directory_delta_transfer_wire_tests_detail

using namespace directory_delta_transfer_wire_tests_detail;

TEST_F(DirectoryDeltaTransferWire, DownloadedFileIsWrittenBelowTheOutputDirectory)
{
	HostSendsFile("sub/inner/ok.txt");

	EXPECT_TRUE(std::filesystem::exists(root / "app" / "dl" / "inner" / "ok.txt"));
}

// The host names a file two directories above the output directory.
TEST_F(DirectoryDeltaTransferWire, FileNameCannotLeaveTheOutputDirectory)
{
	HostSendsFile("sub/../../escaped.txt");

	EXPECT_FALSE(std::filesystem::exists(root / "escaped.txt"));
}

TEST_F(DirectoryDeltaTransferWire, BackslashFileNameCannotLeaveTheOutputDirectory)
{
	HostSendsFile("sub/..\\..\\escaped.txt");

	EXPECT_FALSE(std::filesystem::exists(root / "escaped.txt"));
	EXPECT_FALSE(std::filesystem::exists(root / "app" / "dl" / "..\\..\\escaped.txt"));
}
