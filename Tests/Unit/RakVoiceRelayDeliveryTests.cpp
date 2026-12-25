// Copyright (c) 2026, MafiaHub. MIT license.
//
// How a relay host's frames reach a crowd: one shared copy per frame, ahead of whatever else is queued for each
// listener, dropped rather than delivered late, and never more of one talker than its budget.
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>
#include <vector>
#include "SimulatedNetwork.h"
#include "mafianet/internal_packet.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/plugin_interface2.h"
#include "mafianet/voice.h"

using namespace MafiaNet;

namespace rak_voice_relay_delivery_tests_detail
{
constexpr MessageID fillerId = ID_USER_PACKET_ENUM + 51;

std::vector<unsigned char> RelayFrameFrom(RakNetGUID origin, unsigned short sequence, unsigned payloadBytes = 100)
{
	std::vector<unsigned char> f(RAKVOICE_RELAY_HEADER_SIZE + payloadBytes, 0x5A);
	f[0] = ID_RAKVOICE_RELAY_DATA;
	f[RAKVOICE_RELAY_OFFSET_VERSION] = RAKVOICE_RELAY_FORMAT_VERSION;
	std::memcpy(f.data() + RAKVOICE_RELAY_OFFSET_ORIGIN, &origin.g, sizeof(uint64_t));
	const uint16_t channelId = 0;
	std::memcpy(f.data() + RAKVOICE_RELAY_OFFSET_CHANNEL_ID, &channelId, sizeof(uint16_t));
	std::memcpy(f.data() + RAKVOICE_RELAY_OFFSET_SEQUENCE, &sequence, sizeof(unsigned short));
	return f;
}

unsigned short SequenceOf(const std::vector<unsigned char> &frame)
{
	unsigned short sequence;
	std::memcpy(&sequence, frame.data() + RAKVOICE_RELAY_OFFSET_SEQUENCE, sizeof(sequence));
	return sequence;
}

// What a peer's reliability layers were handed for relay frames, as they went out.
class RelayWire final : public PluginInterface2
{
public:
	bool UsesReliabilityLayer() const override { return true; }

	void OnInternalPacket(InternalPacket *p, unsigned, SystemAddress, TimeMS, int send) override
	{
		if (!send || p->data == nullptr || p->data[0] != ID_RAKVOICE_RELAY_DATA)
		{
			return;
		}
		++copies;
		immediate += p->priority == Priority::Immediate;
		withLifetime += p->expiresAt != 0;
		if (p->allocationScheme == InternalPacket::REF_COUNTED && p->refCountedData != nullptr)
		{
			blocks.insert(p->refCountedData->sharedDataBlock);
		}
	}

	unsigned copies = 0, immediate = 0, withLifetime = 0;
	std::set<const unsigned char *> blocks;
};

class BudgetProbe : public RakVoice
{
public:
	using RakVoice::CountRelayBudgets;
	using RakVoice::TakeRelayBudget;
};

// A relay host forwarding every frame to every listener. The talkers and listeners are bare peers.
struct Rig
{
	SimulatedNetwork net;
	BudgetProbe voice;
	RakPeer *server = nullptr;
	std::vector<RakPeer *> talkers, listeners;
	std::vector<RakNetGUID> to;
	// The listener connected over a path that carries no datagram above 576 bytes, or none.
	int narrowListener = -1;

	bool Start(unsigned talkerCount, unsigned listenerCount)
	{
		const auto connections = static_cast<unsigned short>(talkerCount + listenerCount);
		server = net.AddPeer(connections, connections);
		server->AttachPlugin(&voice);
		voice.SetRelayHost([this](Packet *packet)
		                   { voice.RelayFrame(packet, to.data(), static_cast<int>(to.size())); });
		for (unsigned i = 0; i < talkerCount; ++i)
		{
			talkers.push_back(net.AddPeer(1));
			if (!net.Connect(talkers.back(), server))
			{
				return false;
			}
		}
		for (unsigned i = 0; i < listenerCount; ++i)
		{
			listeners.push_back(net.AddPeer(1));
			if (static_cast<int>(i) == narrowListener)
			{
				SimulatedNetwork::LinkRule narrowPath;
				narrowPath.maxDatagramBytes = 576;
				net.SetLinkBothWays(server, listeners.back(), narrowPath);
			}
			if (!net.Connect(listeners.back(), server))
			{
				return false;
			}
			to.push_back(listeners.back()->GetMyGUID());
		}
		return true;
	}

	void Talk(RakPeer *talker, unsigned short sequence, unsigned payloadBytes = 100)
	{
		const auto frame = RelayFrameFrom(talker->GetMyGUID(), sequence, payloadBytes);
		talker->Send(reinterpret_cast<const char *>(frame.data()), static_cast<int>(frame.size()), Priority::High, Reliability::Unreliable, 0, net.AddressOf(server), false);
	}

	std::vector<unsigned short> Heard(const RakPeer *listener, const RakPeer *talker)
	{
		std::vector<unsigned short> sequences;
		for (const auto &message : net.Inbox(listener))
		{
			if (message.id != ID_RAKVOICE_RELAY_DATA)
			{
				continue;
			}
			Packet view{};
			view.data = const_cast<unsigned char *>(message.data.data());
			view.length = static_cast<unsigned>(message.data.size());
			if (RakVoice::ReadRelayOrigin(&view) == talker->GetMyGUID())
			{
				sequences.push_back(SequenceOf(message.data));
			}
		}
		return sequences;
	}

	// Seconds of reliable traffic at the priority everything else uses, queued for one listener.
	void QueueBacklog(const RakPeer *listener)
	{
		std::vector<char> filler(1000, 'f');
		filler[0] = static_cast<char>(fillerId);
		for (unsigned i = 0; i < 300; ++i)
		{
			server->Send(filler.data(), static_cast<int>(filler.size()), Priority::High, Reliability::ReliableOrdered, 0, net.AddressOf(listener), false);
		}
	}

	~Rig()
	{
		if (server)
		{
			server->DetachPlugin(&voice);
		}
	}
};

SimulatedNetwork::LinkRule SlowLink(SimulatedBottleneck &fifo)
{
	SimulatedNetwork::LinkRule rule;
	rule.delayMs = 20;
	rule.bottleneck = &fifo;
	return rule;
}
} // namespace rak_voice_relay_delivery_tests_detail

using namespace rak_voice_relay_delivery_tests_detail;

TEST(RakVoiceRelayDelivery, ListenersShareOneCopyOfAFrame)
{
	RelayWire wire;
	Rig rig;
	rig.net.SetNewPeerEncryptionMode(EncryptionMode::Plaintext);
	ASSERT_TRUE(rig.Start(1, 3));
	rig.server->AttachPlugin(&wire);
	rig.Talk(rig.talkers[0], 1);
	ASSERT_TRUE(rig.net.RunUntil([&]
	                             { return wire.copies == 3; }, 1000));
	EXPECT_EQ(wire.blocks.size(), 1u);
	for (auto *listener : rig.listeners)
	{
		EXPECT_EQ(rig.Heard(listener, rig.talkers[0]), std::vector<unsigned short>{1});
	}
	rig.server->DetachPlugin(&wire);
}

TEST(RakVoiceRelayDelivery, FramesGoAheadOfAListenersBacklog)
{
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	RelayWire wire;
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1));
	rig.net.SetLink(rig.server, rig.listeners[0], SlowLink(fifo));
	rig.QueueBacklog(rig.listeners[0]);
	rig.net.Step(100);
	rig.server->AttachPlugin(&wire);
	rig.Talk(rig.talkers[0], 1);
	// Nine seconds of replication are ahead of it; a voice frame must not wait for them.
	ASSERT_TRUE(rig.net.RunUntil([&]
	                             { return !rig.Heard(rig.listeners[0], rig.talkers[0]).empty(); }, 400));
	EXPECT_EQ(wire.immediate, wire.copies);
	EXPECT_EQ(wire.withLifetime, wire.copies);
	rig.server->DetachPlugin(&wire);
}

TEST(RakVoiceRelayDelivery, AFrameHeldUpByADeadLinkIsDroppedNotDeliveredLate)
{
	SimulatedBottleneck fifo(256 * 1024, {{0, 32 * 1024}});
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1));
	auto *listener = rig.listeners[0];
	// Only the frames' own lifetime may drop them.
	rig.server->SetUnreliableTimeout(0);
	rig.net.SetLink(rig.server, listener, SlowLink(fifo));
	rig.QueueBacklog(listener);
	rig.net.Step(100);
	SimulatedNetwork::LinkRule dark = SlowLink(fifo);
	dark.dark = true;
	rig.net.SetLink(rig.server, listener, dark);
	rig.net.Step(500);
	// The window is full of datagrams the dead link swallowed: these frames can only queue behind it.
	for (unsigned short sequence = 1; sequence <= 10; ++sequence)
	{
		rig.Talk(rig.talkers[0], sequence);
		rig.net.Step(50);
	}
	rig.net.SetLink(rig.server, listener, SlowLink(fifo));
	rig.net.Step(2000);
	rig.Talk(rig.talkers[0], 11);
	ASSERT_TRUE(rig.net.RunUntil([&]
	                             {
		const auto heard = rig.Heard(listener, rig.talkers[0]);
		return std::find(heard.begin(), heard.end(), 11) != heard.end(); }, 3000));
	const auto heard = rig.Heard(listener, rig.talkers[0]);
	EXPECT_EQ(heard, std::vector<unsigned short>{11});
	RakNetStatistics stats;
	ASSERT_NE(rig.server->GetStatistics(rig.net.AddressOf(listener), &stats), nullptr);
	EXPECT_GT(stats.expiredUnreliableMessages, 0u);
}

TEST(RakVoiceRelayDelivery, AListenerWhosePathCannotCarryAFrameWholeStillGetsItSplit)
{
	Rig rig;
	rig.narrowListener = 1;
	ASSERT_TRUE(rig.Start(1, 2));
	auto *wide = rig.listeners[0], *narrow = rig.listeners[1];
	const unsigned payload = 700;
	ASSERT_GE(rig.server->GetMaxUnfragmentedPayload(wide->GetMyGUID(), Reliability::Unreliable), RAKVOICE_RELAY_HEADER_SIZE + payload);
	ASSERT_LT(rig.server->GetMaxUnfragmentedPayload(narrow->GetMyGUID(), Reliability::Unreliable), RAKVOICE_RELAY_HEADER_SIZE + payload);
	RelayWire wire;
	rig.server->AttachPlugin(&wire);
	rig.Talk(rig.talkers[0], 1, payload);
	ASSERT_TRUE(rig.net.RunUntil([&]
	                             { return !rig.Heard(narrow, rig.talkers[0]).empty(); }, 2000));
	EXPECT_EQ(rig.Heard(wide, rig.talkers[0]), std::vector<unsigned short>{1});
	EXPECT_EQ(rig.Heard(narrow, rig.talkers[0]), std::vector<unsigned short>{1});
	// The wide listener's whole frame and the first part of the narrow one's: both with the frame lifetime.
	EXPECT_EQ(wire.copies, 2u);
	EXPECT_EQ(wire.withLifetime, wire.copies);
	rig.server->DetachPlugin(&wire);
}

TEST(RakVoiceRelayDelivery, ALifetimeOfZeroLeavesOnlyTheConnectionTimeout)
{
	RelayWire wire;
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1));
	rig.voice.SetFrameLifetime(0);
	EXPECT_EQ(rig.voice.GetFrameLifetime(), 0u);
	rig.server->AttachPlugin(&wire);
	rig.Talk(rig.talkers[0], 1);
	ASSERT_TRUE(rig.net.RunUntil([&]
	                             { return wire.copies == 1; }, 1000));
	EXPECT_EQ(wire.withLifetime, 0u);
	rig.server->DetachPlugin(&wire);
}

TEST(RakVoiceRelayBudget, ForwardsATalkerOnlyUpToItsBudget)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1));
	// 114-byte frames: the 1000-byte burst holds eight of them.
	rig.voice.SetRelayRateLimit(2000, 1000);
	for (unsigned short sequence = 1; sequence <= 30; ++sequence)
	{
		rig.Talk(rig.talkers[0], sequence);
	}
	rig.net.Step(300);
	EXPECT_EQ(rig.Heard(rig.listeners[0], rig.talkers[0]).size(), 8u);
	EXPECT_EQ(rig.voice.GetRelayFramesOverBudget(), 22u);
	// The budget refills at its rate, up to the burst again.
	rig.net.Step(1000);
	for (unsigned short sequence = 31; sequence <= 60; ++sequence)
	{
		rig.Talk(rig.talkers[0], sequence);
	}
	rig.net.Step(300);
	EXPECT_EQ(rig.Heard(rig.listeners[0], rig.talkers[0]).size(), 16u);
}

TEST(RakVoiceRelayBudget, TalkersHaveSeparateBudgets)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(2, 1));
	rig.voice.SetRelayRateLimit(2000, 1000);
	for (unsigned short sequence = 1; sequence <= 30; ++sequence)
	{
		rig.Talk(rig.talkers[0], sequence);
	}
	rig.net.Step(300);
	rig.Talk(rig.talkers[1], 1);
	rig.net.Step(300);
	EXPECT_EQ(rig.Heard(rig.listeners[0], rig.talkers[1]), std::vector<unsigned short>{1});
}

TEST(RakVoiceRelayBudget, TheDefaultBudgetCarriesLoudSpeech)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1));
	// 64 kbps of Opus, past anything a voice encoder is set to, in RakVoice's flushes of three frames.
	unsigned short sequence = 0;
	for (unsigned flush = 0; flush < 60; ++flush)
	{
		for (int frame = 0; frame < 3; ++frame)
		{
			rig.Talk(rig.talkers[0], ++sequence, 160);
		}
		rig.net.Step(60);
	}
	rig.net.Step(300);
	EXPECT_EQ(rig.voice.GetRelayFramesOverBudget(), 0u);
	EXPECT_EQ(rig.Heard(rig.listeners[0], rig.talkers[0]).size(), sequence);
}

TEST(RakVoiceRelayBudget, RefillsAcrossTheMillisecondClockWrap)
{
	BudgetProbe voice;
	voice.SetRelayRateLimit(1000, 1000);
	const RakNetGUID talker(7);
	const TimeMS beforeWrap = 0xFFFFFFF0u;
	ASSERT_TRUE(voice.TakeRelayBudget(talker, 1000, beforeWrap));
	EXPECT_FALSE(voice.TakeRelayBudget(talker, 100, beforeWrap));
	// 48 ms later, across the wrap: 48 bytes back, not 100.
	EXPECT_FALSE(voice.TakeRelayBudget(talker, 100, 0x20u));
	// 248 ms after the take: enough.
	EXPECT_TRUE(voice.TakeRelayBudget(talker, 100, 0x20u + 200));
}

TEST(RakVoiceRelayBudget, ATalkersBudgetGoesWithItsConnection)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1));
	rig.Talk(rig.talkers[0], 1);
	rig.net.Step(200);
	EXPECT_EQ(rig.voice.CountRelayBudgets(), 1u);
	rig.talkers[0]->CloseConnection(rig.net.AddressOf(rig.server), true);
	ASSERT_TRUE(rig.net.RunUntil([&]
	                             { return rig.voice.CountRelayBudgets() == 0; }, 3000));
}

namespace rak_voice_relay_delivery_tests_detail
{
const unsigned kFrameSamples = 960;

std::vector<short> Tone(unsigned frame)
{
	std::vector<short> pcm(kFrameSamples);
	for (unsigned i = 0; i < kFrameSamples; ++i)
	{
		pcm[i] = static_cast<short>(8000.0 * std::sin(2.0 * 3.14159265 * 440.0 * (frame * kFrameSamples + i) / 48000.0));
	}
	return pcm;
}
} // namespace rak_voice_relay_delivery_tests_detail

TEST(RakVoiceRelayDelivery, ATalkerSendsItsFramesAheadOfItsOwnTrafficWithALifetime)
{
	RelayWire wire;
	SimulatedNetwork net;
	RakVoice voice;
	auto *server = net.AddPeer(1, 1), *talker = net.AddPeer(1);
	voice.SetRelayMode(true);
	talker->AttachPlugin(&voice);
	voice.Init(48000, kFrameSamples * sizeof(short));
	ASSERT_TRUE(net.Connect(talker, server));
	voice.SetRelayTarget(server->GetMyGUID());
	talker->AttachPlugin(&wire);
	for (unsigned frame = 0; frame < 10; ++frame)
	{
		auto pcm = Tone(frame);
		voice.SendFrame(talker->GetMyGUID(), pcm.data());
		net.Step(20);
	}
	ASSERT_TRUE(net.RunUntil([&]
	                         { return wire.copies >= 5; }, 1000));
	EXPECT_EQ(wire.immediate, wire.copies);
	EXPECT_EQ(wire.withLifetime, wire.copies);
	talker->DetachPlugin(&wire);
	talker->DetachPlugin(&voice);
}
