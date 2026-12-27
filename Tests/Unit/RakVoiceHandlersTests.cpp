/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 *
 *  RakVoice::SetChannelHandler and SetSpeakingHandler: channels opening and closing, and remote
 *  speakers starting and stopping, on the simulated network.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <utility>
#include <vector>

#include "SimulatedNetwork.h"

#include "mafianet/message_identifiers.h"
#include "mafianet/voice.h"

using namespace MafiaNet;

namespace rak_voice_handlers_tests_detail
{
const int kRate = 48000;
const unsigned kFrameSamples = 960; // 20 ms
const unsigned kFrameBytes = kFrameSamples * sizeof(short);

using Changes = std::vector<std::pair<RakNetGUID, bool>>;

// Two peers with a voice plugin each, connected.
struct VoicePair
{
	SimulatedNetwork net;
	std::unique_ptr<RakVoice> aVoice = std::make_unique<RakVoice>(), bVoice = std::make_unique<RakVoice>();
	RakPeer *a = net.AddPeer(2, 2);
	RakPeer *b = net.AddPeer(1);
	Changes aChannels, bChannels, bSpeaking;

	bool Start()
	{
		aVoice->SetChannelHandler([this](RakNetGUID peer, bool open)
		                          { aChannels.emplace_back(peer, open); });
		bVoice->SetChannelHandler([this](RakNetGUID peer, bool open)
		                          { bChannels.emplace_back(peer, open); });
		bVoice->SetSpeakingHandler([this](RakNetGUID speaker, bool speaking)
		                           { bSpeaking.emplace_back(speaker, speaking); });
		a->AttachPlugin(aVoice.get());
		b->AttachPlugin(bVoice.get());
		aVoice->Init(kRate, kFrameBytes);
		bVoice->Init(kRate, kFrameBytes);
		return net.Connect(b, a);
	}

	bool Open()
	{
		aVoice->RequestVoiceChannel(b->GetMyGUID());
		net.Step(200);
		return !aChannels.empty() && !bChannels.empty();
	}

	void Speak(unsigned frames)
	{
		for (unsigned f = 0; f < frames; ++f)
		{
			std::vector<short> pcm(kFrameSamples);
			for (unsigned i = 0; i < kFrameSamples; ++i)
			{
				pcm[i] = static_cast<short>(8000.0 * std::sin(2.0 * 3.14159265 * 440.0 * (f * kFrameSamples + i) / kRate));
			}
			aVoice->SendFrame(b->GetMyGUID(), pcm.data());
			net.Step(20);
		}
	}

	~VoicePair()
	{
		if (aVoice)
		{
			a->DetachPlugin(aVoice.get());
		}
		if (bVoice)
		{
			b->DetachPlugin(bVoice.get());
		}
	}
};
} // namespace rak_voice_handlers_tests_detail

using namespace rak_voice_handlers_tests_detail;

TEST(RakVoiceHandlers, BothSidesHearAChannelOpenAndClose)
{
	VoicePair pair;
	ASSERT_TRUE(pair.Start());
	EXPECT_TRUE(pair.aChannels.empty());
	ASSERT_TRUE(pair.Open());
	EXPECT_EQ((Changes{{pair.b->GetMyGUID(), true}}), pair.aChannels);
	EXPECT_EQ((Changes{{pair.a->GetMyGUID(), true}}), pair.bChannels);
	pair.aVoice->CloseVoiceChannel(pair.b->GetMyGUID());
	pair.net.Step(200);
	EXPECT_EQ((Changes{{pair.b->GetMyGUID(), true}, {pair.b->GetMyGUID(), false}}), pair.aChannels);
	EXPECT_EQ((Changes{{pair.a->GetMyGUID(), true}, {pair.a->GetMyGUID(), false}}), pair.bChannels);
}

TEST(RakVoiceHandlers, ALostConnectionClosesTheChannel)
{
	VoicePair pair;
	ASSERT_TRUE(pair.Start());
	ASSERT_TRUE(pair.Open());
	pair.b->CloseConnection(pair.net.AddressOf(pair.a), true);
	pair.net.Step(500);
	EXPECT_EQ((Changes{{pair.b->GetMyGUID(), true}, {pair.b->GetMyGUID(), false}}), pair.aChannels);
}

TEST(RakVoiceHandlers, ASpeakerStartsAtTheirFirstFrameAndStopsOnceSilent)
{
	VoicePair pair;
	ASSERT_TRUE(pair.Start());
	ASSERT_TRUE(pair.Open());
	pair.Speak(25);
	EXPECT_EQ((Changes{{pair.a->GetMyGUID(), true}}), pair.bSpeaking);
	pair.net.Step(100);
	EXPECT_EQ(1u, pair.bSpeaking.size()) << "a gap in speech is not its end";
	pair.net.Step(RAKVOICE_SPEAKING_HOLD_MS + 200);
	EXPECT_EQ((Changes{{pair.a->GetMyGUID(), true}, {pair.a->GetMyGUID(), false}}), pair.bSpeaking);
	pair.Speak(10);
	EXPECT_EQ(3u, pair.bSpeaking.size()) << "and starts again";
}

TEST(RakVoiceHandlers, ASpeakerWhoseChannelClosesStops)
{
	VoicePair pair;
	ASSERT_TRUE(pair.Start());
	ASSERT_TRUE(pair.Open());
	pair.Speak(10);
	ASSERT_EQ(1u, pair.bSpeaking.size());
	pair.bVoice->CloseVoiceChannel(pair.a->GetMyGUID());
	EXPECT_EQ((Changes{{pair.a->GetMyGUID(), true}, {pair.a->GetMyGUID(), false}}), pair.bSpeaking);
}

TEST(RakVoiceHandlers, AHandlerSetWhileSomeoneSpeaksHearsOfThem)
{
	VoicePair pair;
	ASSERT_TRUE(pair.Start());
	ASSERT_TRUE(pair.Open());
	pair.Speak(10);
	ASSERT_EQ(1u, pair.bSpeaking.size());
	Changes later;
	pair.bVoice->SetSpeakingHandler(nullptr);
	pair.bVoice->SetSpeakingHandler([&](RakNetGUID speaker, bool speaking)
	                                { later.emplace_back(speaker, speaking); });
	pair.Speak(5);
	EXPECT_EQ((Changes{{pair.a->GetMyGUID(), true}}), later);
	EXPECT_EQ(1u, pair.bSpeaking.size());
}

TEST(RakVoiceHandlers, TheDestructorCallsNoHandler)
{
	VoicePair pair;
	ASSERT_TRUE(pair.Start());
	ASSERT_TRUE(pair.Open());
	pair.Speak(5);
	pair.b->DetachPlugin(pair.bVoice.get());
	pair.bVoice.reset();
	EXPECT_EQ(1u, pair.bChannels.size());
	EXPECT_EQ(1u, pair.bSpeaking.size());
}

// A payload no decoder takes is not speech.
TEST(RakVoiceHandlers, RejectedPayloadsDoNotKeepASpeakerSpeaking)
{
	VoicePair pair;
	ASSERT_TRUE(pair.Start());
	ASSERT_TRUE(pair.Open());
	pair.Speak(10);
	ASSERT_EQ(1u, pair.bSpeaking.size());
	std::vector<char> bytes(3 + RAKVOICE_MAX_FRAME_PAYLOAD + 1, 0);
	bytes[0] = static_cast<char>(ID_RAKVOICE_DATA);
	for (int i = 0; i < 10; ++i)
	{
		ASSERT_NE(0u, pair.a->Send(bytes.data(), static_cast<int>(bytes.size()), Priority::High, Reliability::ReliableOrdered, 0, pair.b->GetMyGUID(), false));
		pair.net.Step(100);
	}
	EXPECT_EQ((Changes{{pair.a->GetMyGUID(), true}, {pair.a->GetMyGUID(), false}}), pair.bSpeaking);
}

// The encoder's channel stays one when the mode or the peer is gone before the channel is.
TEST(RakVoiceHandlers, TheEncoderChannelIsNotReportedOnceRelayModeIsOff)
{
	SimulatedNetwork net;
	RakVoice voice;
	Changes channels;
	voice.SetChannelHandler([&](RakNetGUID peer, bool open)
	                        { channels.emplace_back(peer, open); });
	auto *peer = net.AddPeer(1);
	peer->AttachPlugin(&voice);
	voice.SetRelayMode(true);
	voice.Init(kRate, kFrameBytes);
	voice.SetRelayMode(false);
	voice.Deinit();
	EXPECT_TRUE(channels.empty());
	peer->DetachPlugin(&voice);
}

// The channel a relay-mode client keeps for its own encoder is not one with a peer.
TEST(RakVoiceHandlers, RelayModeReportsRemoteSpeakersOnly)
{
	SimulatedNetwork net;
	RakVoice voice;
	Changes channels;
	voice.SetChannelHandler([&](RakNetGUID peer, bool open)
	                        { channels.emplace_back(peer, open); });
	voice.SetRelayMode(true);
	auto *peer = net.AddPeer(1);
	peer->AttachPlugin(&voice);
	voice.Init(kRate, kFrameBytes);
	voice.SetRelayMode(true);
	net.Step(50);
	EXPECT_TRUE(channels.empty());
	voice.Deinit();
	EXPECT_TRUE(channels.empty());
	peer->DetachPlugin(&voice);
}
