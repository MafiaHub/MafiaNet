// Copyright (c) 2026, MafiaHub. MIT license.
//
// A relay host that batches (SetRelayBatching): what it forwards to one listener during the delay goes in one
// datagram, a full batch goes at once, a listener decodes every frame of a batch, and nothing a client sends can
// pass for a batch.
#include <gtest/gtest.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>
#include "SimulatedNetwork.h"
#include "mafianet/internal_packet.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/plugin_interface2.h"
#include "mafianet/voice.h"

using namespace MafiaNet;

namespace rak_voice_relay_batching_tests_detail
{
std::vector<unsigned char> Frame(RakNetGUID origin, unsigned short sequence, unsigned payloadBytes = 100)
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

// The frames of what a listener was sent: one per plain frame, each frame of a batch.
struct Heard
{
	unsigned datagrams = 0, batches = 0;
	std::map<uint64_t, std::vector<unsigned short>> byOrigin;

	unsigned Frames() const
	{
		unsigned n = 0;
		for (const auto &e : byOrigin)
		{
			n += static_cast<unsigned>(e.second.size());
		}
		return n;
	}
};

void AddFrame(Heard &heard, const unsigned char *data, unsigned length)
{
	if (length <= RAKVOICE_RELAY_HEADER_SIZE || data[RAKVOICE_RELAY_OFFSET_VERSION] != RAKVOICE_RELAY_FORMAT_VERSION)
	{
		return;
	}
	uint64_t origin;
	unsigned short sequence;
	std::memcpy(&origin, data + RAKVOICE_RELAY_OFFSET_ORIGIN, sizeof(origin));
	std::memcpy(&sequence, data + RAKVOICE_RELAY_OFFSET_SEQUENCE, sizeof(sequence));
	heard.byOrigin[origin].push_back(sequence);
}

Heard Read(std::vector<SimulatedNetwork::Message> &inbox)
{
	Heard heard;
	for (const auto &message : inbox)
	{
		if (message.id != ID_RAKVOICE_RELAY_DATA || message.data.size() <= RAKVOICE_RELAY_OFFSET_VERSION)
		{
			continue;
		}
		++heard.datagrams;
		const unsigned char *d = message.data.data();
		const unsigned n = static_cast<unsigned>(message.data.size());
		if (d[RAKVOICE_RELAY_OFFSET_VERSION] != RAKVOICE_RELAY_BATCH_VERSION)
		{
			AddFrame(heard, d, n);
			continue;
		}
		++heard.batches;
		unsigned offset = RAKVOICE_RELAY_BATCH_HEADER_SIZE;
		while (offset + sizeof(uint16_t) <= n)
		{
			uint16_t length;
			std::memcpy(&length, d + offset, sizeof(length));
			offset += sizeof(length);
			if (length > n - offset)
			{
				break;
			}
			AddFrame(heard, d + offset, length);
			offset += length;
		}
	}
	return heard;
}

// What the host's reliability layer was handed for voice.
class Wire final : public PluginInterface2
{
public:
	bool UsesReliabilityLayer() const override { return true; }

	void OnInternalPacket(InternalPacket *p, unsigned, SystemAddress, TimeMS, int send) override
	{
		if (send && p->data != nullptr && p->data[0] == ID_RAKVOICE_RELAY_DATA)
		{
			++datagrams;
		}
	}

	unsigned datagrams = 0;
};

// The relay's bookkeeping, which has no public view.
class InspectedVoice final : public RakVoice
{
public:
	uint64_t Examined()
	{
		std::lock_guard<std::mutex> lock(relayBatchMutex);
		return relayBatchesExamined;
	}

	size_t Listeners()
	{
		std::lock_guard<std::mutex> lock(relayBatchMutex);
		return relayBatches.size();
	}
};

struct Rig
{
	SimulatedNetwork net;
	InspectedVoice voice;
	RakPeer *server = nullptr;
	std::vector<RakPeer *> talkers, listeners;
	std::vector<RakNetGUID> to;
	// The listener connected over a path that carries no datagram above 576 bytes, or none.
	int narrowListener = -1;

	bool Start(unsigned talkerCount, unsigned listenerCount, TimeMS batchMs)
	{
		const auto connections = static_cast<unsigned short>(talkerCount + listenerCount);
		server = net.AddPeer(connections, connections);
		server->AttachPlugin(&voice);
		voice.SetRelayHost([this](Packet *packet)
		                   { voice.RelayFrame(packet, to.data(), static_cast<int>(to.size())); });
		voice.SetRelayBatching(batchMs);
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

	void Send(RakPeer *from, const std::vector<unsigned char> &bytes)
	{
		from->Send(reinterpret_cast<const char *>(bytes.data()), static_cast<int>(bytes.size()), Priority::High, Reliability::Unreliable, 0, net.AddressOf(server), false);
	}

	void Talk(RakPeer *talker, unsigned short sequence, unsigned payloadBytes = 100) { Send(talker, Frame(talker->GetMyGUID(), sequence, payloadBytes)); }

	~Rig()
	{
		if (server)
		{
			server->DetachPlugin(&voice);
		}
	}
};
} // namespace rak_voice_relay_batching_tests_detail

using namespace rak_voice_relay_batching_tests_detail;

TEST(RakVoiceRelayBatching, IsOffByDefault)
{
	RakVoice voice;
	EXPECT_EQ(voice.GetRelayBatching(), 0u);
}

TEST(RakVoiceRelayBatching, AListenerGetsItsTalkersInOneDatagram)
{
	Rig rig;
	Wire wire;
	ASSERT_TRUE(rig.Start(4, 2, 10));
	rig.server->AttachPlugin(&wire);
	for (auto *talker : rig.talkers)
	{
		rig.Talk(talker, 7);
	}
	rig.net.Step(100);
	for (auto *listener : rig.listeners)
	{
		const Heard heard = Read(rig.net.Inbox(listener));
		EXPECT_EQ(heard.datagrams, 1u);
		EXPECT_EQ(heard.batches, 1u);
		ASSERT_EQ(heard.byOrigin.size(), 4u);
		for (auto *talker : rig.talkers)
		{
			EXPECT_EQ(heard.byOrigin.at(talker->GetMyGUID().g), std::vector<unsigned short>{7});
		}
	}
	EXPECT_EQ(wire.datagrams, 2u);
	EXPECT_EQ(rig.voice.GetRelayBatchesSent(), 2u);
	EXPECT_EQ(rig.voice.GetRelayBatchedFrames(), 8u);
	rig.server->DetachPlugin(&wire);
}

TEST(RakVoiceRelayBatching, WithoutBatchingEachFrameIsItsOwnDatagram)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(4, 1, 0));
	for (auto *talker : rig.talkers)
	{
		rig.Talk(talker, 1);
	}
	rig.net.Step(100);
	const Heard heard = Read(rig.net.Inbox(rig.listeners[0]));
	EXPECT_EQ(heard.datagrams, 4u);
	EXPECT_EQ(heard.batches, 0u);
	EXPECT_EQ(heard.Frames(), 4u);
}

TEST(RakVoiceRelayBatching, ALoneFrameWaitsNoLongerThanTheDelay)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 30));
	rig.Talk(rig.talkers[0], 1);
	rig.net.Step(15);
	EXPECT_EQ(Read(rig.net.Inbox(rig.listeners[0])).Frames(), 0u);
	rig.net.Step(60);
	const Heard heard = Read(rig.net.Inbox(rig.listeners[0]));
	EXPECT_EQ(heard.Frames(), 1u);
	// Alone in its batch, it goes as a plain frame, readable by any listener.
	EXPECT_EQ(heard.batches, 0u);
	EXPECT_EQ(rig.voice.GetRelayBatchesSent(), 0u);
}

TEST(RakVoiceRelayBatching, AFullBatchGoesAtOnceAndNothingIsLost)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 1000));
	// 118 bytes with its length: nine fit under RAKVOICE_RELAY_BATCH_MAX_BYTES.
	for (unsigned short sequence = 1; sequence <= 20; ++sequence)
	{
		rig.Talk(rig.talkers[0], sequence);
	}
	rig.net.Step(100);
	Heard heard = Read(rig.net.Inbox(rig.listeners[0]));
	EXPECT_EQ(heard.batches, 2u);
	EXPECT_EQ(heard.Frames(), 18u);
	rig.net.Step(1100);
	heard = Read(rig.net.Inbox(rig.listeners[0]));
	EXPECT_EQ(heard.batches, 3u);
	std::vector<unsigned short> expected;
	for (unsigned short sequence = 1; sequence <= 20; ++sequence)
	{
		expected.push_back(sequence);
	}
	EXPECT_EQ(heard.byOrigin.at(rig.talkers[0]->GetMyGUID().g), expected);
}

TEST(RakVoiceRelayBatching, AFrameTooLargeToShareGoesAlone)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 10));
	rig.Talk(rig.talkers[0], 1, RAKVOICE_RELAY_BATCH_MAX_BYTES);
	rig.net.Step(100);
	const Heard heard = Read(rig.net.Inbox(rig.listeners[0]));
	EXPECT_EQ(heard.batches, 0u);
	EXPECT_EQ(heard.Frames(), 1u);
}

TEST(RakVoiceRelayBatching, AFrameTooLargeToShareGoesAfterWhatWaits)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 1000));
	rig.Talk(rig.talkers[0], 1);
	rig.Talk(rig.talkers[0], 2);
	rig.Talk(rig.talkers[0], 3, RAKVOICE_RELAY_BATCH_MAX_BYTES);
	rig.net.Step(100);
	const Heard heard = Read(rig.net.Inbox(rig.listeners[0]));
	EXPECT_EQ(heard.byOrigin.at(rig.talkers[0]->GetMyGUID().g), (std::vector<unsigned short>{1, 2, 3}));
}

TEST(RakVoiceRelayBatching, ANarrowListenerGetsItsBatchesSplitAndWhole)
{
	Rig rig;
	rig.narrowListener = 1;
	ASSERT_TRUE(rig.Start(1, 2, 1000));
	// Two full batches (about 1,060 bytes each) and a third that waits: more than a 576-byte path carries whole.
	for (unsigned short sequence = 1; sequence <= 20; ++sequence)
	{
		rig.Talk(rig.talkers[0], sequence);
	}
	rig.net.Step(1100);
	std::vector<unsigned short> expected;
	for (unsigned short sequence = 1; sequence <= 20; ++sequence)
	{
		expected.push_back(sequence);
	}
	for (RakPeer *listener : rig.listeners)
	{
		const Heard heard = Read(rig.net.Inbox(listener));
		EXPECT_EQ(heard.batches, 3u);
		EXPECT_EQ(heard.byOrigin.at(rig.talkers[0]->GetMyGUID().g), expected);
	}
}

TEST(RakVoiceRelayBatching, ABatchFilledExactlyGoesAtOnce)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 1000));
	// Two frames whose lengths and bytes take exactly RAKVOICE_RELAY_BATCH_MAX_BYTES.
	const unsigned payload = RAKVOICE_RELAY_BATCH_MAX_BYTES / 2 - sizeof(uint16_t) - RAKVOICE_RELAY_HEADER_SIZE;
	rig.Talk(rig.talkers[0], 1, payload);
	rig.Talk(rig.talkers[0], 2, payload);
	rig.net.Step(100);
	const Heard heard = Read(rig.net.Inbox(rig.listeners[0]));
	EXPECT_EQ(heard.batches, 1u);
	EXPECT_EQ(heard.Frames(), 2u);
}

TEST(RakVoiceRelayBatching, TurningItOffKeepsEachTalkersOrder)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 1000));
	rig.Talk(rig.talkers[0], 1);
	rig.net.Step(20);
	rig.voice.SetRelayBatching(0);
	rig.Talk(rig.talkers[0], 2);
	rig.net.Step(100);
	const Heard heard = Read(rig.net.Inbox(rig.listeners[0]));
	EXPECT_EQ(heard.byOrigin.at(rig.talkers[0]->GetMyGUID().g), (std::vector<unsigned short>{1, 2}));
}

TEST(RakVoiceRelayBatching, ADetachDropsWhatWaits)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 1000));
	rig.Talk(rig.talkers[0], 1);
	rig.net.Step(20);
	rig.server->DetachPlugin(&rig.voice);
	rig.server->AttachPlugin(&rig.voice);
	rig.net.Step(1100);
	EXPECT_EQ(Read(rig.net.Inbox(rig.listeners[0])).Frames(), 0u);
	EXPECT_EQ(rig.voice.GetRelayBatchesSent(), 0u);
}

// The network thread updates thousands of times a second, for every datagram: an update with no batch due must not
// go over the listeners.
TEST(RakVoiceRelayBatching, AnUpdateWithNothingDueExaminesNoListener)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 8, 500));
	rig.Talk(rig.talkers[0], 1);
	rig.net.Step(50);
	ASSERT_EQ(rig.voice.Listeners(), 8u);
	const uint64_t before = rig.voice.Examined();
	rig.net.Step(200);
	EXPECT_EQ(rig.voice.Examined(), before);
	rig.net.Step(400);
	for (auto *listener : rig.listeners)
	{
		EXPECT_EQ(Read(rig.net.Inbox(listener)).Frames(), 1u);
	}
	EXPECT_EQ(rig.voice.Examined(), before + 8);
}

TEST(RakVoiceRelayBatching, ABatchStartedAfterAFullOneWaitsItsOwnDelay)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 200));
	for (unsigned short sequence = 1; sequence <= 5; ++sequence)
	{
		rig.Talk(rig.talkers[0], sequence);
	}
	rig.net.Step(150);
	// Nine fit: the first batch goes full, and the tenth frame starts one that is due 200 ms from here.
	for (unsigned short sequence = 6; sequence <= 10; ++sequence)
	{
		rig.Talk(rig.talkers[0], sequence);
	}
	rig.net.Step(120);
	EXPECT_EQ(Read(rig.net.Inbox(rig.listeners[0])).Frames(), 9u);
	rig.net.Step(120);
	EXPECT_EQ(Read(rig.net.Inbox(rig.listeners[0])).Frames(), 10u);
}

TEST(RakVoiceRelayBatching, AShorterDelayAppliesToWhatWaits)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 1000));
	rig.Talk(rig.talkers[0], 1);
	rig.net.Step(50);
	rig.voice.SetRelayBatching(100);
	rig.net.Step(100);
	EXPECT_EQ(Read(rig.net.Inbox(rig.listeners[0])).Frames(), 1u);
}

TEST(RakVoiceRelayBatching, AListenerWhoHearsNobodyLeavesTheTable)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 3, 10));
	rig.Talk(rig.talkers[0], 1);
	rig.net.Step(500);
	EXPECT_EQ(rig.voice.Listeners(), 3u);
	rig.net.Step(2000);
	EXPECT_EQ(rig.voice.Listeners(), 0u);
}

TEST(RakVoiceRelayBatching, AClientCannotSendABatchThroughTheRelay)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 10));
	auto *talker = rig.talkers[0];
	// A batch as the host would build it, carrying a frame that claims another origin.
	const auto inner = Frame(rig.listeners[0]->GetMyGUID(), 1);
	std::vector<unsigned char> batch = {static_cast<unsigned char>(ID_RAKVOICE_RELAY_DATA), RAKVOICE_RELAY_BATCH_VERSION};
	const uint16_t length = static_cast<uint16_t>(inner.size());
	batch.resize(batch.size() + sizeof(length));
	std::memcpy(batch.data() + RAKVOICE_RELAY_BATCH_HEADER_SIZE, &length, sizeof(length));
	batch.insert(batch.end(), inner.begin(), inner.end());
	batch.resize(std::max<size_t>(batch.size(), RAKVOICE_RELAY_HEADER_SIZE + 1), 0);
	rig.Send(talker, batch);
	rig.net.Step(100);
	EXPECT_EQ(Read(rig.net.Inbox(rig.listeners[0])).datagrams, 0u);
	EXPECT_EQ(rig.voice.GetRelayBatchedFrames(), 0u);
}

TEST(RakVoiceRelayBatching, TurningItOffSendsWhatWaits)
{
	Rig rig;
	ASSERT_TRUE(rig.Start(1, 1, 1000));
	rig.Talk(rig.talkers[0], 1);
	rig.net.Step(20);
	EXPECT_EQ(Read(rig.net.Inbox(rig.listeners[0])).Frames(), 0u);
	rig.voice.SetRelayBatching(0);
	rig.net.Step(50);
	EXPECT_EQ(Read(rig.net.Inbox(rig.listeners[0])).Frames(), 1u);
}

namespace rak_voice_relay_batching_tests_detail
{
const unsigned kFrameSamples = 960;

std::vector<short> Tone(unsigned frame, double hz)
{
	std::vector<short> pcm(kFrameSamples);
	for (unsigned i = 0; i < kFrameSamples; ++i)
	{
		pcm[i] = static_cast<short>(8000.0 * std::sin(2.0 * 3.14159265 * hz * (frame * kFrameSamples + i) / 48000.0));
	}
	return pcm;
}
} // namespace rak_voice_relay_batching_tests_detail

TEST(RakVoiceRelayBatching, AListenerDecodesEveryFrameOfItsBatches)
{
	SimulatedNetwork net;
	RakVoice host, talkerVoice[2], listenerVoice;
	auto *server = net.AddPeer(3, 3);
	RakPeer *talkers[2] = {net.AddPeer(1), net.AddPeer(1)};
	auto *listener = net.AddPeer(1);
	server->AttachPlugin(&host);
	std::vector<RakNetGUID> to;
	host.SetRelayHost([&](Packet *packet)
	                  { host.RelayFrame(packet, to.data(), static_cast<int>(to.size())); });
	host.SetRelayBatching(10);
	for (int i = 0; i < 2; ++i)
	{
		talkerVoice[i].SetRelayMode(true);
		talkers[i]->AttachPlugin(&talkerVoice[i]);
		talkerVoice[i].Init(48000, kFrameSamples * sizeof(short));
		ASSERT_TRUE(net.Connect(talkers[i], server));
		talkerVoice[i].SetRelayTarget(server->GetMyGUID());
	}
	listenerVoice.SetRelayMode(true);
	listenerVoice.SetPerSpeakerOutput(true);
	std::map<uint64_t, unsigned> decoded;
	listenerVoice.SetSpeakerFrameHandler([&](RakNetGUID origin, const short *, unsigned)
	                                     { ++decoded[origin.g]; });
	listener->AttachPlugin(&listenerVoice);
	listenerVoice.Init(48000, kFrameSamples * sizeof(short));
	ASSERT_TRUE(net.Connect(listener, server));
	listenerVoice.SetRelayTarget(server->GetMyGUID());
	to.push_back(listener->GetMyGUID());
	for (unsigned frame = 0; frame < 25; ++frame)
	{
		for (int i = 0; i < 2; ++i)
		{
			auto pcm = Tone(frame, 300.0 + 200.0 * i);
			talkerVoice[i].SendFrame(talkers[i]->GetMyGUID(), pcm.data());
		}
		net.Step(20);
	}
	net.Step(500);
	EXPECT_GT(host.GetRelayBatchesSent(), 0u);
	EXPECT_LT(host.GetRelayBatchesSent(), host.GetRelayBatchedFrames());
	for (int i = 0; i < 2; ++i)
	{
		EXPECT_GE(decoded[talkers[i]->GetMyGUID().g], 15u) << "talker " << i;
	}
	for (int i = 0; i < 2; ++i)
	{
		talkers[i]->DetachPlugin(&talkerVoice[i]);
	}
	listener->DetachPlugin(&listenerVoice);
	server->DetachPlugin(&host);
}

TEST(RakVoiceRelayBatching, AHostileBatchDecodesNothingAndReadsNoFurther)
{
	SimulatedNetwork net;
	RakVoice listenerVoice;
	auto *server = net.AddPeer(1, 1);
	auto *listener = net.AddPeer(1);
	listenerVoice.SetRelayMode(true);
	listenerVoice.SetPerSpeakerOutput(true);
	unsigned decoded = 0;
	listenerVoice.SetSpeakerFrameHandler([&](RakNetGUID, const short *, unsigned)
	                                     { ++decoded; });
	listener->AttachPlugin(&listenerVoice);
	listenerVoice.Init(48000, kFrameSamples * sizeof(short));
	ASSERT_TRUE(net.Connect(listener, server));
	const auto send = [&](const std::vector<unsigned char> &bytes)
	{ server->Send(reinterpret_cast<const char *>(bytes.data()), static_cast<int>(bytes.size()), Priority::High, Reliability::Unreliable, 0, net.AddressOf(listener), false); };
	const unsigned char id = ID_RAKVOICE_RELAY_DATA, v2 = RAKVOICE_RELAY_BATCH_VERSION;
	// Lengths past the end, a zero length, a batch inside a batch, a truncated length.
	send({id, v2, 0xFF, 0xFF, 1, 2, 3});
	send({id, v2, 0, 0, 0, 0});
	send({id, v2, 6, 0, id, v2, 2, 0, 0, 0});
	send({id, v2, 9});
	net.Step(200);
	EXPECT_EQ(decoded, 0u);
	listener->DetachPlugin(&listenerVoice);
}
