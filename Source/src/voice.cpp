/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2017-2020, SLikeSoft UG (haftungsbeschränkt)
 *  Modified work: Copyright (c) 2024, MafiaHub - Opus migration
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

#include "mafianet/voice.h"
#include <algorithm>
#include <cstdlib>
#include <opus.h>
#include <rnnoise.h>
#include "mafianet/bit_stream.h"
#include "mafianet/packet_priority.h"
#include "mafianet/message_identifiers.h"
#include "mafianet/peer_interface.h"
#include "mafianet/reliability_layer.h"
#include <stdlib.h>
#include <cstring>
#include "mafianet/get_time.h"
#include "steady_time.h"

#ifdef _DEBUG
#include <stdio.h>
#endif

using namespace MafiaNet;

#define SAMPLESIZE 2
// Single definition lives in voice.h so relay hosts can bound inbound frames.
#define MAX_OPUS_PACKET_SIZE ((int) MafiaNet::RAKVOICE_MAX_OPUS_PACKET_SIZE)

// RNNoise frame size is fixed at 480 samples (10ms at 48kHz)
#define RNNOISE_FRAME_SIZE 480

int MafiaNet::VoiceChannelComp(const RakNetGUID &key, VoiceChannel *const &data)
{
	if (key < data->guid)
	{
		return -1;
	}
	if (key == data->guid)
	{
		return 0;
	}
	return 1;
}

unsigned RakVoice::FindVoiceChannel(RakNetGUID guid, bool *objectExists) const
{
	const auto it = std::lower_bound(voiceChannels.begin(), voiceChannels.end(), guid,
	                                 [](VoiceChannel *const &channel, const RakNetGUID &key)
	                                 { return VoiceChannelComp(key, channel) > 0; });
	*objectExists = it != voiceChannels.end() && (*it)->guid == guid;
	return (unsigned) (it - voiceChannels.begin());
}

bool RakVoice::HasVoiceChannel(RakNetGUID guid) const
{
	bool objectExists;
	FindVoiceChannel(guid, &objectExists);
	return objectExists;
}

RakVoice::RakVoice()
{
	bufferedOutput = nullptr;
	// Only assigned in Init(), but Update() reads them and a relay host never calls Init().
	// Leaving them indeterminate makes that read UB, and a non-zero zeroBufferedOutput would
	// send the zeroing loop through the null bufferedOutput for a garbage count.
	bufferedOutputCount = 0;
	zeroBufferedOutput = false;
	defaultVADState = true;
	defaultDENOISEState = false;
	defaultBitrate = 0;
	defaultComplexity = -1;
	defaultVBRState = false;
	defaultSignalType = OPUS_SIGNAL_VOICE;
	loopbackMode = false;
	sampleRate = 0;
	bufferSizeBytes = 0;
	relayMode = false;
	relayHost = false;
	hasPendingRelay = false;
	perSpeakerOutput = false;
	networkThreadCodec = false;
	maxDecodedSpeakers = 0;
	relayTarget = UNASSIGNED_RAKNET_GUID;
	frameOrderingChannel = 0;
	controlOrderingChannel = 0;
	frameLifetimeMs = RAKVOICE_FRAME_LIFETIME_MS;
	relayBytesPerSecond = RAKVOICE_RELAY_BYTES_PER_SECOND;
	relayBurstBytes = RAKVOICE_RELAY_BURST_BYTES;
	relayFramesOverBudget = 0;
	relayBatchDelayMs = 0;
	relayBatchesSent = 0;
	relayBatchedFrames = 0;
}

void RakVoice::SetFrameLifetime(MafiaNet::TimeMS lifetimeMs)
{
	frameLifetimeMs = lifetimeMs;
}

MafiaNet::TimeMS RakVoice::GetFrameLifetime(void) const
{
	return frameLifetimeMs;
}

void RakVoice::SetRelayRateLimit(unsigned bytesPerSecond, unsigned burstBytes)
{
	std::lock_guard<std::mutex> lock(relayBudgetMutex);
	relayBytesPerSecond = bytesPerSecond;
	relayBurstBytes = burstBytes;
	relayBudgets.clear();
}

uint64_t RakVoice::GetRelayFramesOverBudget(void) const
{
	std::lock_guard<std::mutex> lock(relayBudgetMutex);
	return relayFramesOverBudget;
}

size_t RakVoice::CountRelayBudgets(void) const
{
	std::lock_guard<std::mutex> lock(relayBudgetMutex);
	return relayBudgets.size();
}

RakVoice::~RakVoice()
{
	// What they refer to may be gone already.
	SetChannelHandler(nullptr);
	SetSpeakingHandler(nullptr);
	Deinit();
}

int RakVoice::GetFrameSizeSamples(int sampleRate)
{
	// 20ms frame size for all sample rates
	return sampleRate / 50; // sampleRate * 0.020
}

void RakVoice::Init(unsigned short newSampleRate, unsigned newBufferSizeBytes)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	RakAssert(newSampleRate == 8000 || newSampleRate == 16000 || newSampleRate == 24000 || newSampleRate == 48000);
	sampleRate = newSampleRate;
	bufferSizeBytes = newBufferSizeBytes;
	bufferedOutputCount = newBufferSizeBytes / SAMPLESIZE;
	bufferedOutput = (float *) std::malloc(sizeof(float) * bufferedOutputCount);
	for (unsigned i = 0; i < bufferedOutputCount; i++)
	{
		bufferedOutput[i] = 0.0f;
	}
	zeroBufferedOutput = false;

	if (relayMode && rakPeerInterface != nullptr)
	{
		// Local encoder state for the outgoing stream; see SetRelayMode.
		GetOrCreateChannel(rakPeerInterface->GetMyGUID());
	}
}

void RakVoice::Deinit(void)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	if (bufferedOutput)
	{
		std::free(bufferedOutput);
		bufferedOutput = nullptr;
		CloseAllChannels();
	}
}

void RakVoice::SetLoopbackMode(bool enabled)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	if (enabled)
	{
		Packet p;
		MafiaNet::BitStream out;
		out.Write((unsigned char) ID_RAKVOICE_OPEN_CHANNEL_REQUEST);
		out.Write((int32_t) sampleRate);
		p.data = out.GetData();
		p.systemAddress = MafiaNet::UNASSIGNED_SYSTEM_ADDRESS;
		p.guid = UNASSIGNED_RAKNET_GUID;
		p.length = out.GetNumberOfBytesUsed();
		OpenChannel(&p);
	}
	else
	{
		FreeChannelMemory(UNASSIGNED_RAKNET_GUID);
	}
	loopbackMode = enabled;
}

bool RakVoice::IsLoopbackMode(void) const
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	return loopbackMode;
}

void RakVoice::SetRelayMode(bool enable)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	relayMode = enable;

	// SendFrame() requires an open channel to hold the encoder and the outgoing ring, and
	// the normal way to get one is the RequestVoiceChannel handshake with a peer. There is
	// no peer to handshake with in relay mode, so open a channel keyed on our own GUID and
	// use it purely as local encoder state. Only meaningful once Init() has run, so the
	// client calls SetRelayMode before Init and this is re-checked there.
	if (enable && rakPeerInterface != nullptr && IsInitialized())
	{
		GetOrCreateChannel(rakPeerInterface->GetMyGUID());
	}
}

void RakVoice::SetRelayTarget(RakNetGUID server)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	relayTarget = server;
}

void RakVoice::SetRelayHost(std::function<void(Packet *packet)> relay)
{
	// Swapped under the lock OnReceiveNetworkThread calls it under, so a relay being replaced is
	// never mid-call when this returns.
	if (relayThread.load() == std::this_thread::get_id())
	{
		// From inside the running relay, which holds the lock: swap once it returns.
		pendingRelay = std::move(relay);
		hasPendingRelay = true;
		return;
	}

	relayFrameHandlerMutex.Lock();
	relayHost = static_cast<bool>(relay);
	relayFrameHandler = std::move(relay);
	relayFrameHandlerMutex.Unlock();
}

bool RakVoice::SetOrderingChannels(char frameChannel, char controlChannel)
{
	// char is unsigned on ARM; compare as signed so a negative channel is rejected
	// the same way on every platform.
	const int frame = static_cast<signed char>(frameChannel);
	const int control = static_cast<signed char>(controlChannel);
	if (frame < 0 || frame >= NUMBER_OF_ORDERED_STREAMS || control < 0 || control >= NUMBER_OF_ORDERED_STREAMS)
	{
		return false;
	}
	frameOrderingChannel = frameChannel;
	controlOrderingChannel = controlChannel;
	return true;
}

void RakVoice::SetPerSpeakerOutput(bool enable)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	perSpeakerOutput = enable;
}

void RakVoice::SetMaxDecodedSpeakers(unsigned maxSpeakers)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	// Clamped rather than honoured as-is: RAKVOICE_MAX_RELAY_SPEAKERS bounds the allocation
	// this class is willing to hold at all, so a larger request cannot be granted and
	// storing it would misreport the effective cap through GetMaxDecodedSpeakers.
	if (maxSpeakers > RAKVOICE_MAX_RELAY_SPEAKERS)
	{
		maxSpeakers = RAKVOICE_MAX_RELAY_SPEAKERS;
	}

	maxDecodedSpeakers = maxSpeakers;
}

unsigned RakVoice::GetMaxDecodedSpeakers(void) const
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	return maxDecodedSpeakers;
}

unsigned RakVoice::CountRelaySpeakers(void) const
{
	RakNetGUID self = rakPeerInterface != nullptr ? rakPeerInterface->GetMyGUID() : UNASSIGNED_RAKNET_GUID;

	unsigned count = 0;
	for (unsigned i = 0; i < voiceChannels.size(); i++)
	{
		if (voiceChannels[i]->guid != self)
		{
			count++;
		}
	}

	return count;
}

bool RakVoice::EvictIdlestRelaySpeaker(MafiaNet::TimeMS now)
{
	RakNetGUID self = rakPeerInterface != nullptr ? rakPeerInterface->GetMyGUID() : UNASSIGNED_RAKNET_GUID;

	unsigned victim = (unsigned) -1;
	MafiaNet::TimeMS victimIdle = 0;

	for (unsigned i = 0; i < voiceChannels.size(); i++)
	{
		VoiceChannel *channel = voiceChannels[i];

		// Never the self-keyed channel: it holds the outgoing encoder, is never decoded into,
		// and so would always look like the idlest candidate.
		if (channel->guid == self)
		{
			continue;
		}

		// Unsigned subtraction, so a lastDecode stamped in the future (a clock that moved
		// backwards) wraps to a huge idle time and would make that channel look like the best
		// victim. Treat it as freshly active instead.
		if (now < channel->lastDecode)
		{
			continue;
		}

		const MafiaNet::TimeMS idle = now - channel->lastDecode;
		if (victim == (unsigned) -1 || idle > victimIdle)
		{
			victim = i;
			victimIdle = idle;
		}
	}

	if (victim == (unsigned) -1 || victimIdle < RAKVOICE_RELAY_EVICT_IDLE_MS)
	{
		return false;
	}

	FreeChannelMemory(victim, true);
	return true;
}

RakNetGUID RakVoice::ReadRelayOrigin(Packet *packet)
{
	if (packet == nullptr)
	{
		return UNASSIGNED_RAKNET_GUID;
	}
	return ReadRelayOriginBytes(packet->data, packet->length);
}

RakNetGUID RakVoice::ReadRelayOriginBytes(const unsigned char *data, unsigned length)
{
	// Offsets are derived in voice.h, so this stays correct as the header grows.
	if (data == nullptr || length < RAKVOICE_RELAY_OFFSET_ORIGIN + sizeof(uint64_t))
	{
		return UNASSIGNED_RAKNET_GUID;
	}

	// Reject unknown wire formats (a batch among them) before trusting any field position.
	if (data[RAKVOICE_RELAY_OFFSET_VERSION] != RAKVOICE_RELAY_FORMAT_VERSION)
	{
		return UNASSIGNED_RAKNET_GUID;
	}

	RakNetGUID origin;
	memcpy(&origin.g, data + RAKVOICE_RELAY_OFFSET_ORIGIN, sizeof(uint64_t));
	return origin;
}

// Steady: a batch waits in the order of its time (relayBatchesWaiting), which GetTimeMS() breaks when the system clock is
// set back.
static MafiaNet::TimeMS RelayBatchClock()
{
	return (MafiaNet::TimeMS)(MafiaNet::GetSteadyTimeUS() / 1000);
}

void RakVoice::RelayFrame(Packet *packet, const RakNetGUID *recipients, int count)
{
	// Forward the payload untouched. The origin GUID is already in the header, written by
	// the talker, so the server does not need to rewrite anything and never decodes.
	if (packet == nullptr || rakPeerInterface == nullptr)
	{
		return;
	}

	if (recipients == nullptr || count <= 0)
	{
		return;
	}

	// Validate centrally rather than trusting each host to remember. A host that
	// forgets any of these is silently exploitable, so the safe path is the default
	// one: callers may re-check, but they cannot forget.
	if (packet->length <= RAKVOICE_RELAY_HEADER_SIZE ||
	    packet->length > RAKVOICE_RELAY_HEADER_SIZE + RAKVOICE_MAX_OPUS_PACKET_SIZE ||
	    packet->data[0] != ID_RAKVOICE_RELAY_DATA)
	{
		return;
	}

	// Anti-impersonation: the origin is written by the client, so a modified client
	// could stamp another player's GUID and be relayed as them. packet->guid is the
	// transport-authenticated sender and is the only trustworthy identity here.
	if (ReadRelayOrigin(packet) != packet->guid)
	{
		return;
	}

	if (!TakeRelayBudget(packet->guid, packet->length, MafiaNet::GetTimeMS()))
	{
		return;
	}

	MafiaNet::DatagramSendOptions options;
	// Immediate: a frame is placed near the front of each listener's queue instead of behind the
	// replication backlog of a busy connection. It is small and bounded by the talker's budget.
	options.priority = MafiaNet::Priority::Immediate;
	// Unreliable, NOT UnreliableSequenced: every relayed frame reaches the recipient from
	// a single sender (the server) on one ordering channel, so all speakers would share one
	// sequence stream and whichever speaker lost the race would be discarded whenever two
	// people talk at once. The relay header carries a per-speaker sequence number that
	// already drives PLC, so ordering is handled a layer up.
	options.reliability = MafiaNet::Reliability::Unreliable;
	options.lifetimeMs = frameLifetimeMs;

	// Every relay send (this one, and the batches UpdateNetworkThread flushes) goes in one order, whatever thread
	// RelayFrame runs on and whenever batching is turned on or off: a frame never leaves ahead of what was batched
	// before it. Uncontended on a host that relays from the network thread alone.
	std::lock_guard<std::mutex> order(relayOrderMutex);
	const MafiaNet::TimeMS batchDelay = relayBatchDelayMs;
	if (batchDelay > 0)
	{
		// A frame too large to share a datagram goes alone, after what already waits for its listeners.
		const bool fits = sizeof(uint16_t) + packet->length <= RAKVOICE_RELAY_BATCH_MAX_BYTES;
		const uint16_t frameLength = (uint16_t) packet->length;
		std::vector<OutgoingBatch> ready;
		{
			std::lock_guard<std::mutex> lock(relayBatchMutex);
			const MafiaNet::TimeMS now = RelayBatchClock();
			for (int i = 0; i < count; i++)
			{
				if (recipients[i] == UNASSIGNED_RAKNET_GUID)
				{
					continue;
				}
				if (!fits)
				{
					auto waiting = relayBatches.find(recipients[i].g);
					if (waiting != relayBatches.end())
					{
						TakeRelayBatch(recipients[i].g, waiting->second, ready);
					}
					continue;
				}
				RelayBatch &batch = relayBatches[recipients[i].g];
				// Full: what it holds goes now, and this frame starts the next one.
				if (batch.frames > 0 &&
				    batch.bytes.size() - RAKVOICE_RELAY_BATCH_HEADER_SIZE + sizeof(uint16_t) + frameLength > RAKVOICE_RELAY_BATCH_MAX_BYTES)
				{
					TakeRelayBatch(recipients[i].g, batch, ready);
				}
				if (batch.frames == 0)
				{
					batch.bytes.clear();
					batch.bytes.reserve(RAKVOICE_RELAY_BATCH_HEADER_SIZE + RAKVOICE_RELAY_BATCH_MAX_BYTES);
					batch.bytes.push_back((unsigned char) ID_RAKVOICE_RELAY_DATA);
					batch.bytes.push_back(RAKVOICE_RELAY_BATCH_VERSION);
					batch.firstFrameAt = now;
					relayBatchesWaiting.push_back(WaitingBatch{recipients[i].g, now});
				}
				const size_t at = batch.bytes.size();
				batch.bytes.resize(at + sizeof(uint16_t) + frameLength);
				memcpy(batch.bytes.data() + at, &frameLength, sizeof(uint16_t));
				memcpy(batch.bytes.data() + at + sizeof(uint16_t), packet->data, frameLength);
				batch.frames++;
				batch.lastUsedAt = now;
				// Full: no frame fits any more (a frame is at least its header and one byte), so it goes now.
				if (batch.bytes.size() - RAKVOICE_RELAY_BATCH_HEADER_SIZE + sizeof(uint16_t) + RAKVOICE_RELAY_HEADER_SIZE + 1 > RAKVOICE_RELAY_BATCH_MAX_BYTES)
				{
					TakeRelayBatch(recipients[i].g, batch, ready);
				}
			}
		}
		SendRelayBatches(ready);
		if (fits)
		{
			return;
		}
	}
	else if (relayBatchingUsed)
	{
		// Batching was turned off: what still waits for these listeners goes before this frame.
		std::vector<OutgoingBatch> ready;
		{
			std::lock_guard<std::mutex> lock(relayBatchMutex);
			for (int i = 0; i < count && !relayBatches.empty(); i++)
			{
				auto waiting = relayBatches.find(recipients[i].g);
				if (waiting != relayBatches.end())
				{
					TakeRelayBatch(recipients[i].g, waiting->second, ready);
				}
			}
		}
		SendRelayBatches(ready);
	}

	const MafiaNet::DatagramFanOutResult fanOut =
	    rakPeerInterface->SendDatagramToMany((const char *) packet->data, (int) packet->length, options, recipients, (unsigned) count);
	if (fanOut.queued == (unsigned) count)
	{
		return;
	}

	// A listener whose path has stepped down below the frame (MTU 576, and Opus well past any voice bitrate)
	// was skipped: it gets the frame split, with the same lifetime until its first part is sent. One that is
	// no longer connected reads 0.
	options.splitIfTooLarge = true;
	for (int i = 0; i < count; i++)
	{
		const unsigned limit = rakPeerInterface->GetMaxUnfragmentedPayload(recipients[i], options.reliability);
		if (limit != 0 && limit < packet->length)
		{
			rakPeerInterface->SendDatagram((const char *) packet->data, (int) packet->length, options, recipients[i]);
		}
	}
}

void RakVoice::SetRelayBatching(MafiaNet::TimeMS maxDelayMs)
{
	// Turned off, what waits is not sent from this thread: the network thread sends it (UpdateNetworkThread, or the
	// next RelayFrame for those listeners), so it still leaves before any frame relayed after this call.
	if (maxDelayMs > 0)
	{
		relayBatchingUsed = true;
	}
	relayBatchDelayMs = maxDelayMs;
}

MafiaNet::TimeMS RakVoice::GetRelayBatching(void) const
{
	return relayBatchDelayMs;
}

uint64_t RakVoice::GetRelayBatchesSent(void) const
{
	return relayBatchesSent;
}

uint64_t RakVoice::GetRelayBatchedFrames(void) const
{
	return relayBatchedFrames;
}

// Under relayBatchMutex: moves what \a batch holds into \a out and leaves it empty.
void RakVoice::TakeRelayBatch(uint64_t listener, RelayBatch &batch, std::vector<OutgoingBatch> &out)
{
	if (batch.frames > 0)
	{
		out.push_back(OutgoingBatch{listener, std::move(batch.bytes), batch.frames});
	}
	batch.bytes = std::vector<unsigned char>();
	batch.frames = 0;
}

// Without relayBatchMutex: RakPeer may take its own locks, and calls OnClosedConnection, which takes this one.
void RakVoice::SendRelayBatches(std::vector<OutgoingBatch> &batches)
{
	if (batches.empty() || rakPeerInterface == nullptr)
	{
		return;
	}
	MafiaNet::DatagramSendOptions options;
	// As a frame alone: ahead of the backlog, unreliable, dropped once too old to play.
	options.priority = MafiaNet::Priority::Immediate;
	options.reliability = MafiaNet::Reliability::Unreliable;
	options.lifetimeMs = frameLifetimeMs;
	// One listener per send: a path stepped down below the batch (MTU 576) gets it split, as RelayFrame() does
	// for a lone frame, still with its lifetime until its first part is sent.
	options.splitIfTooLarge = true;
	for (OutgoingBatch &batch : batches)
	{
		RakNetGUID guid;
		guid.g = batch.listener;
		if (batch.frames == 1)
		{
			// One frame: as it would have gone without batching, readable by any listener.
			const unsigned char *frame = batch.bytes.data() + RAKVOICE_RELAY_BATCH_HEADER_SIZE + sizeof(uint16_t);
			const int frameLength = (int) (batch.bytes.size() - RAKVOICE_RELAY_BATCH_HEADER_SIZE - sizeof(uint16_t));
			rakPeerInterface->SendDatagram((const char *) frame, frameLength, options, guid);
			continue;
		}
		// A listener gone since its batch was taken is NotConnected: its frames were not sent.
		if (rakPeerInterface->SendDatagram((const char *) batch.bytes.data(), (int) batch.bytes.size(), options, guid).status ==
		    MafiaNet::DatagramSendStatus::Queued)
		{
			relayBatchesSent++;
			relayBatchedFrames += batch.frames;
		}
	}
	batches.clear();
}

void RakVoice::FlushRelayBatches(void)
{
	if (!relayBatchingUsed)
	{
		return;
	}
	std::lock_guard<std::mutex> order(relayOrderMutex);
	std::vector<OutgoingBatch> ready;
	{
		std::lock_guard<std::mutex> lock(relayBatchMutex);
		if (relayBatches.empty())
		{
			relayBatchesWaiting.clear();
			return;
		}
		const MafiaNet::TimeMS now = RelayBatchClock();
		const MafiaNet::TimeMS delay = relayBatchDelayMs;
		// TimeMS wraps: compared as differences.
		while (!relayBatchesWaiting.empty() && (MafiaNet::TimeMS)(now - relayBatchesWaiting.front().firstFrameAt) >= delay)
		{
			const WaitingBatch waiting = relayBatchesWaiting.front();
			relayBatchesWaiting.pop_front();
			++relayBatchesExamined;
			auto entry = relayBatches.find(waiting.listener);
			// Gone early, and maybe followed by a batch that has its own place in the queue.
			if (entry != relayBatches.end() && entry->second.frames > 0 && entry->second.firstFrameAt == waiting.firstFrameAt)
			{
				TakeRelayBatch(entry->first, entry->second, ready);
			}
		}
		if ((MafiaNet::TimeMS)(now - relayListenersSweptAt) >= 1000)
		{
			ForgetIdleRelayListeners(now);
		}
	}
	SendRelayBatches(ready);
}

// Under relayBatchMutex, once a second: a listener sent nothing for a second leaves the table, so it stays as small as
// who is hearing someone, also when its connection closed before a last frame was queued for it.
void RakVoice::ForgetIdleRelayListeners(MafiaNet::TimeMS now)
{
	relayListenersSweptAt = now;
	for (auto entry = relayBatches.begin(); entry != relayBatches.end();)
	{
		++relayBatchesExamined;
		if (entry->second.frames == 0 && (MafiaNet::TimeMS)(now - entry->second.lastUsedAt) > 1000)
		{
			entry = relayBatches.erase(entry);
		}
		else
		{
			++entry;
		}
	}
}

bool RakVoice::TakeRelayBudget(RakNetGUID talker, unsigned bytes, MafiaNet::TimeMS now)
{
	std::lock_guard<std::mutex> lock(relayBudgetMutex);
	if (relayBytesPerSecond == 0)
	{
		return true;
	}
	auto inserted = relayBudgets.emplace(talker.g, RelayBudget{(double) relayBurstBytes, now});
	RelayBudget &budget = inserted.first->second;
	// TimeMS is 32 bits and wraps every 49.7 days: unsigned subtraction measures across the wrap, and a
	// difference in the upper half is the clock seen going backwards, which refills nothing.
	const MafiaNet::TimeMS elapsed = now - budget.refilledAt;
	if (!inserted.second && elapsed != 0 && elapsed < 0x80000000u)
	{
		budget.tokens = (std::min)((double) relayBurstBytes, budget.tokens + (double) elapsed * relayBytesPerSecond / 1000.0);
		budget.refilledAt = now;
	}
	if (budget.tokens < bytes)
	{
		relayFramesOverBudget++;
		return false;
	}
	budget.tokens -= bytes;
	return true;
}

void RakVoice::RequestVoiceChannel(RakNetGUID recipient)
{
	MafiaNet::BitStream out;
	out.Write((unsigned char) ID_RAKVOICE_OPEN_CHANNEL_REQUEST);
	out.Write((int32_t) sampleRate);
	SendUnified(&out, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, controlOrderingChannel, recipient, false);
}

void RakVoice::CloseVoiceChannel(RakNetGUID recipient)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	// Tested before FreeChannelMemory, which removes the entry. Without this a peer that
	// never opened a channel -- every peer on a server that attaches RakVoice purely as a
	// relay host -- would still be sent ID_RAKVOICE_CLOSE_CHANNEL on a clean disconnect,
	// which a client with no RakVoice attached sees as an unknown packet id.
	if (!HasVoiceChannel(recipient))
	{
		return;
	}

	FreeChannelMemory(recipient);
	MafiaNet::BitStream out;
	out.Write((unsigned char) ID_RAKVOICE_CLOSE_CHANNEL);
	SendUnified(&out, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, controlOrderingChannel, recipient, false);
}

void RakVoice::CloseAllChannels(void)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	MafiaNet::BitStream out;
	out.Write((unsigned char) ID_RAKVOICE_CLOSE_CHANNEL);

	// Without a peer, the close for the loopback channel is delivered to ourselves and frees
	// that channel inside SendUnified, so the list can shrink under the loop.
	while (voiceChannels.size() > 0)
	{
		const unsigned index = (unsigned) (voiceChannels.size() - 1);
		const RakNetGUID guid = voiceChannels[index]->guid;
		SendUnified(&out, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, controlOrderingChannel, guid, false);
		if (index < voiceChannels.size() && voiceChannels[index]->guid == guid)
		{
			FreeChannelMemory(index, true);
		}
	}
}

bool RakVoice::SendFrame(RakNetGUID recipient, void *inputBuffer)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	bool objectExists;
	unsigned index;
	VoiceChannel *channel;

	index = FindVoiceChannel(recipient, &objectExists);
	if (objectExists)
	{
		unsigned totalBufferSize;
		unsigned remainingBufferSize;

		channel = voiceChannels[index];

		totalBufferSize = bufferSizeBytes * FRAME_OUTGOING_BUFFER_COUNT;
		if (channel->outgoingWriteIndex >= channel->outgoingReadIndex)
		{
			remainingBufferSize = totalBufferSize - (channel->outgoingWriteIndex - channel->outgoingReadIndex);
		}
		else
		{
			remainingBufferSize = channel->outgoingReadIndex - channel->outgoingWriteIndex;
		}

		RakAssert(remainingBufferSize > 0 && remainingBufferSize <= totalBufferSize);

		memcpy(channel->outgoingBuffer + channel->outgoingWriteIndex, inputBuffer, bufferSizeBytes);

		RakAssert(channel->outgoingWriteIndex + bufferSizeBytes <= totalBufferSize);

		channel->outgoingWriteIndex += bufferSizeBytes;
		RakAssert(channel->outgoingWriteIndex <= totalBufferSize);
		if (channel->outgoingWriteIndex == totalBufferSize)
		{
			channel->outgoingWriteIndex = 0;
		}

		if (bufferSizeBytes >= remainingBufferSize)
		{
			RakAssert(0); // Buffer overflow warning
			channel->outgoingReadIndex = (channel->outgoingReadIndex + channel->frameSizeSamples * SAMPLESIZE) % totalBufferSize;
		}

		return true;
	}

	return false;
}

bool RakVoice::IsSendingVoiceDataTo(RakNetGUID recipient)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	bool objectExists;
	unsigned index;
	index = FindVoiceChannel(recipient, &objectExists);

	if (objectExists)
	{
		return voiceChannels[index]->isSendingVoiceData;
	}
	return false;
}

void RakVoice::ReceiveFrame(void *outputBuffer)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	short *out = (short *) outputBuffer;
	for (unsigned i = 0; i < bufferSizeBytes / SAMPLESIZE; i++)
	{
		if (bufferedOutput[i] > 32767.0f)
		{
			out[i] = 32767;
		}
		else if (bufferedOutput[i] < -32768.0f)
		{
			out[i] = -32768;
		}
		else
		{
			out[i] = (short) bufferedOutput[i];
		}
	}

	zeroBufferedOutput = true;
}

int RakVoice::GetSampleRate(void) const
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	return sampleRate;
}

int RakVoice::GetBufferSizeBytes(void) const
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	return bufferSizeBytes;
}

bool RakVoice::IsInitialized(void) const
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	return bufferedOutput != nullptr;
}

RakPeerInterface *RakVoice::GetRakPeerInterface(void) const
{
	return rakPeerInterface;
}

unsigned RakVoice::GetBufferedBytesToSend(RakNetGUID guid) const
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	bool objectExists;
	VoiceChannel *channel;
	unsigned totalBufferSize = bufferSizeBytes * FRAME_OUTGOING_BUFFER_COUNT;

	if (guid != UNASSIGNED_RAKNET_GUID)
	{
		unsigned index = FindVoiceChannel(guid, &objectExists);
		if (objectExists)
		{
			channel = voiceChannels[index];
			if (channel->outgoingWriteIndex >= channel->outgoingReadIndex)
			{
				return channel->outgoingWriteIndex - channel->outgoingReadIndex;
			}
			else
			{
				return channel->outgoingWriteIndex + (totalBufferSize - channel->outgoingReadIndex);
			}
		}
	}
	else
	{
		unsigned total = 0;
		for (unsigned i = 0; i < voiceChannels.size(); i++)
		{
			channel = voiceChannels[i];
			if (channel->outgoingWriteIndex >= channel->outgoingReadIndex)
			{
				total += channel->outgoingWriteIndex - channel->outgoingReadIndex;
			}
			else
			{
				total += channel->outgoingWriteIndex + (totalBufferSize - channel->outgoingReadIndex);
			}
		}
		return total;
	}

	return 0;
}

unsigned RakVoice::GetBufferedBytesToReturn(RakNetGUID guid) const
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	bool objectExists;
	VoiceChannel *channel;
	unsigned totalBufferSize = bufferSizeBytes * FRAME_OUTGOING_BUFFER_COUNT;

	if (guid != UNASSIGNED_RAKNET_GUID)
	{
		unsigned index = FindVoiceChannel(guid, &objectExists);
		if (objectExists)
		{
			channel = voiceChannels[index];
			if (channel->incomingReadIndex <= channel->incomingWriteIndex)
			{
				return channel->incomingWriteIndex - channel->incomingReadIndex;
			}
			else
			{
				return totalBufferSize - channel->incomingReadIndex + channel->incomingWriteIndex;
			}
		}
	}
	else
	{
		unsigned total = 0;
		for (unsigned i = 0; i < voiceChannels.size(); i++)
		{
			channel = voiceChannels[i];
			if (channel->incomingReadIndex <= channel->incomingWriteIndex)
			{
				total += channel->incomingWriteIndex - channel->incomingReadIndex;
			}
			else
			{
				total += totalBufferSize - channel->incomingReadIndex + channel->incomingWriteIndex;
			}
		}
		return total;
	}
	return 0;
}

void RakVoice::OnShutdown(void)
{
	{
		std::lock_guard<std::recursive_mutex> lock(codecMutex);
		CloseAllChannels();
	}
	DropRelayBatches();
}

void RakVoice::OnDetach(void)
{
	// A detached plugin gets no network-thread call: what waits would go, too late, after a reattach.
	DropRelayBatches();
}

void RakVoice::DropRelayBatches(void)
{
	std::lock_guard<std::mutex> lock(relayBatchMutex);
	relayBatches.clear();
	relayBatchesWaiting.clear();
}

void RakVoice::Update(void)
{
	if (networkThreadCodec == false)
	{
		RunCodec();
	}
}

void RakVoice::UpdateNetworkThread(void)
{
	if (networkThreadCodec)
	{
		RunCodec();
	}
	// Also once no longer a relay host: what was batched before still goes.
	FlushRelayBatches();
}

void RakVoice::SetNetworkThreadCodec(bool enable)
{
	networkThreadCodec = enable;
}

void RakVoice::SetSpeakerFrameHandler(std::function<void(RakNetGUID origin, const short *samples, unsigned sampleCount)> handler)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	speakerFrameHandler = std::move(handler);
}

void RakVoice::SetChannelHandler(std::function<void(RakNetGUID peer, bool open)> handler)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	channelHandler = std::move(handler);
}

void RakVoice::SetSpeakingHandler(std::function<void(RakNetGUID speaker, bool speaking)> handler)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	speakingHandler = std::move(handler);
	for (VoiceChannel *channel : voiceChannels)
	{
		channel->speaking = false; // the new handler was told of nobody
	}
}

void RakVoice::RunCodec(void)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	unsigned i, j, bytesAvailable, opusFramesAvailable, opusBlockSize;
	unsigned bytesWaitingToReturn;
	VoiceChannel *channel;
	char *inputBuffer;
	unsigned char encodedBuffer[MAX_OPUS_PACKET_SIZE];
	char tempOutput[2048];
	static const int headerSize = sizeof(unsigned char) + sizeof(unsigned short);

	// A relay host attaches the plugin without ever calling Init(): it forwards payloads
	// through RelayFrame() and owns no codec. Everything below operates on the buffered
	// output and the voice channels, neither of which exists before Init(), so there is
	// genuinely nothing to do -- including for a relay host, whose channel list is always
	// empty (OnOpenChannelRequest refuses to open one while bufferedOutput is null).
	if (!IsInitialized())
	{
		return;
	}

	tempOutput[0] = ID_RAKVOICE_DATA;

	MafiaNet::TimeMS currentTime = MafiaNet::GetTimeMS();
	unsigned totalBufferSize = bufferSizeBytes * FRAME_OUTGOING_BUFFER_COUNT;

	if (zeroBufferedOutput)
	{
		for (i = 0; i < bufferedOutputCount; i++)
		{
			bufferedOutput[i] = 0.0f;
		}
		for (i = 0; i < voiceChannels.size(); i++)
		{
			voiceChannels[i]->copiedOutgoingBufferToBufferedOutput = false;
		}
		zeroBufferedOutput = false;
	}

	if (relayMode)
	{
		// Relay speakers are peers of the server, not of us, so OnClosedConnection never
		// fires for them and nothing else would ever free their channels. Reap the ones we
		// have stopped hearing from. Walked backwards so removal cannot skip an entry.
		// Never reaps the self-keyed channel: it holds our outgoing encoder state, which is
		// written by SendFrame() and never decoded into.
		RakNetGUID selfGuid = rakPeerInterface != nullptr ? rakPeerInterface->GetMyGUID() : UNASSIGNED_RAKNET_GUID;
		for (i = (unsigned) voiceChannels.size(); i > 0; i--)
		{
			channel = voiceChannels[i - 1];
			if (channel->guid == selfGuid)
			{
				continue;
			}
			if (currentTime - channel->lastDecode > RAKVOICE_RELAY_CHANNEL_TIMEOUT_MS)
			{
				FreeChannelMemory(i - 1, true);
			}
		}
	}

	// A gap behind the last frame of a burst must not wait for the next burst to be noticed.
	for (i = 0; i < voiceChannels.size(); i++)
	{
		SettleHeldFrames(voiceChannels[i], currentTime);
		if (voiceChannels[i]->speaking && currentTime - voiceChannels[i]->lastDecode > RAKVOICE_SPEAKING_HOLD_MS)
		{
			voiceChannels[i]->speaking = false;
			speakingHandler(voiceChannels[i]->guid, false);
		}
	}

	for (i = 0; i < voiceChannels.size(); i++)
	{
		channel = voiceChannels[i];

		if (currentTime - channel->lastSend > 50) // Throttle to 20 sends a second
		{
			channel->isSendingVoiceData = false;

			if (channel->outgoingWriteIndex >= channel->outgoingReadIndex)
			{
				bytesAvailable = channel->outgoingWriteIndex - channel->outgoingReadIndex;
			}
			else
			{
				bytesAvailable = channel->outgoingWriteIndex + (totalBufferSize - channel->outgoingReadIndex);
			}

			opusBlockSize = channel->frameSizeSamples * SAMPLESIZE;
			opusFramesAvailable = bytesAvailable / opusBlockSize;

			// A decode-only relay channel has no encoder; it also never has outgoing bytes,
			// so this is belt and braces. Always true off the relay path.
			if (opusFramesAvailable > 0 && channel->encoder != nullptr)
			{
				while (opusFramesAvailable-- > 0)
				{
					// Get input buffer, handling wrap-around
					if (channel->outgoingReadIndex + opusBlockSize > totalBufferSize)
					{
						// Copy wrapped data to temp buffer
						unsigned firstPart = totalBufferSize - channel->outgoingReadIndex;
						memcpy(tempOutput + headerSize, channel->outgoingBuffer + channel->outgoingReadIndex, firstPart);
						memcpy(tempOutput + headerSize + firstPart, channel->outgoingBuffer, opusBlockSize - firstPart);
						inputBuffer = tempOutput + headerSize;
					}
					else
					{
						inputBuffer = channel->outgoingBuffer + channel->outgoingReadIndex;
					}

					short *samples = (short *) inputBuffer;

					// Apply RNNoise denoising if enabled
					if (defaultDENOISEState && channel->denoiser)
					{
						// RNNoise works at 48kHz with 480 sample frames
						// For other sample rates, we skip denoising (or could resample)
						//
						// NOTE: unreachable at the MafiaHub Framework's frame size.
						// GetFrameSizeSamples() returns sampleRate/50, i.e. 960 (20ms) at 48kHz,
						// which is what Framework::Voice::kFrameSamples uses, so this branch never
						// runs and voice ships undenoised. Fixing it means either 10ms frames or
						// running RNNoise twice per frame with shared state; see the voice design
						// spec, deferred to M2.
						if (sampleRate == 48000 && channel->frameSizeSamples == RNNOISE_FRAME_SIZE)
						{
							float floatSamples[RNNOISE_FRAME_SIZE];
							for (int s = 0; s < RNNOISE_FRAME_SIZE; s++)
							{
								floatSamples[s] = (float) samples[s];
							}

							rnnoise_process_frame(channel->denoiser, floatSamples, floatSamples);

							for (int s = 0; s < RNNOISE_FRAME_SIZE; s++)
							{
								samples[s] = (short) floatSamples[s];
							}
						}
					}

					// Bound the encoder by what actually fits in tempOutput after the largest
					// header, not by MAX_OPUS_PACKET_SIZE (4000 > sizeof(tempOutput)).
					int encodedBytes = EncodeFrame(channel, samples, encodedBuffer, (int) (sizeof(tempOutput) - RAKVOICE_RELAY_HEADER_SIZE));

					channel->outgoingReadIndex = (channel->outgoingReadIndex + opusBlockSize) % totalBufferSize;

					if (encodedBytes == 0)
					{
						continue;
					}

					channel->isSendingVoiceData = true;

					if (relayMode)
					{
						// Build packet: ID (1 byte) + format version (1 byte) + origin guid (8 bytes)
						// + channel id (2 bytes) + message number (2 bytes) + encoded data
						RakNetGUID self = rakPeerInterface->GetMyGUID();
						uint16_t channelId = 0; // M1: proximity only. M2 sets this per channel.

						tempOutput[0] = ID_RAKVOICE_RELAY_DATA;
						tempOutput[RAKVOICE_RELAY_OFFSET_VERSION] = (char) RAKVOICE_RELAY_FORMAT_VERSION;
						memcpy(tempOutput + RAKVOICE_RELAY_OFFSET_ORIGIN, &self.g, sizeof(uint64_t));
						memcpy(tempOutput + RAKVOICE_RELAY_OFFSET_CHANNEL_ID, &channelId, sizeof(uint16_t));
						memcpy(tempOutput + RAKVOICE_RELAY_OFFSET_SEQUENCE, &channel->outgoingMessageNumber, sizeof(unsigned short));
						memcpy(tempOutput + RAKVOICE_RELAY_HEADER_SIZE, encodedBuffer, encodedBytes);
						channel->outgoingMessageNumber++;

						MafiaNet::DatagramSendOptions options;
						options.priority = MafiaNet::Priority::Immediate;
						options.reliability = MafiaNet::Reliability::UnreliableSequenced;
						options.orderingChannel = frameOrderingChannel;
						options.lifetimeMs = frameLifetimeMs;
						// A path too small for the frame whole (an MTU stepped down to 576) gets it split, still
						// with its lifetime until its first part is sent.
						options.splitIfTooLarge = true;
						rakPeerInterface->SendDatagram(tempOutput, encodedBytes + (int) RAKVOICE_RELAY_HEADER_SIZE, options, relayTarget);
					}
					else
					{
						// Build packet: ID (1 byte) + message number (2 bytes) + encoded data
						tempOutput[0] = ID_RAKVOICE_DATA;
						memcpy(tempOutput + 1, &channel->outgoingMessageNumber, sizeof(unsigned short));
						memcpy(tempOutput + headerSize, encodedBuffer, encodedBytes);
						channel->outgoingMessageNumber++;

						MafiaNet::BitStream tempOutputBs((unsigned char *) tempOutput, encodedBytes + headerSize, false);
						SendUnified(&tempOutputBs, MafiaNet::Priority::High, MafiaNet::Reliability::Unreliable, 0, channel->guid, false);

						if (loopbackMode)
						{
							Packet p;
							p.length = encodedBytes + headerSize;
							p.data = (unsigned char *) tempOutput;
							p.guid = channel->guid;
							p.systemAddress = rakPeerInterface->GetSystemAddressFromGuid(p.guid);
							OnVoiceData(&p);
						}
					}
				}

				channel->lastSend = currentTime;
			}
		}

		// Mix incoming audio to output buffer.
		// With per-speaker output the ring buffers still fill, but nothing is summed here:
		// ReceiveFrameFrom() drains each speaker individually instead.
		if (perSpeakerOutput == false && channel->copiedOutgoingBufferToBufferedOutput == false)
		{
			if (channel->incomingReadIndex <= channel->incomingWriteIndex)
			{
				bytesWaitingToReturn = channel->incomingWriteIndex - channel->incomingReadIndex;
			}
			else
			{
				bytesWaitingToReturn = totalBufferSize - channel->incomingReadIndex + channel->incomingWriteIndex;
			}

			if (bytesWaitingToReturn == 0)
			{
				channel->bufferOutput = true;
			}
			else if (channel->bufferOutput == false || bytesWaitingToReturn > bufferSizeBytes * 2)
			{
				channel->copiedOutgoingBufferToBufferedOutput = true;
				channel->bufferOutput = false;

				if (bytesWaitingToReturn > bufferSizeBytes)
				{
					bytesWaitingToReturn = bufferSizeBytes;
				}
				else
				{
					channel->incomingWriteIndex = channel->incomingReadIndex + bufferSizeBytes;
					if (channel->incomingWriteIndex >= totalBufferSize)
					{
						channel->incomingWriteIndex -= totalBufferSize;
					}
				}

				short *in = (short *) (channel->incomingBuffer + channel->incomingReadIndex);
				for (j = 0; j < bytesWaitingToReturn / SAMPLESIZE; j++)
				{
					bufferedOutput[j] += in[j % (totalBufferSize / SAMPLESIZE)];
				}

				channel->incomingReadIndex += bufferSizeBytes;
				if (channel->incomingReadIndex >= totalBufferSize)
				{
					channel->incomingReadIndex -= totalBufferSize;
				}
			}
		}
	}
}

PluginReceiveResult RakVoice::OnReceive(Packet *packet)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	RakAssert(packet);

	// Every branch below dispatches on data[0]; an empty packet would read past the
	// buffer before any handler gets a chance to validate.
	if (packet == nullptr || packet->length == 0)
	{
		return RR_CONTINUE_PROCESSING;
	}

	switch (packet->data[0])
	{
	case ID_RAKVOICE_OPEN_CHANNEL_REQUEST:
		OnOpenChannelRequest(packet);
		break;
	case ID_RAKVOICE_OPEN_CHANNEL_REPLY:
		OnOpenChannelReply(packet);
		break;
	case ID_RAKVOICE_CLOSE_CHANNEL:
		FreeChannelMemory(packet->guid);
		break;
	case ID_RAKVOICE_DATA:
		OnVoiceData(packet);
		return RR_STOP_PROCESSING_AND_DEALLOCATE;
	case ID_RAKVOICE_RELAY_DATA:
		// A relay host never decodes. OnReceiveNetworkThread relays these before they are
		// queued; one only gets here if it was queued just before SetRelayHost() took effect.
		if (relayHost)
		{
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		OnRelayVoiceData(packet);
		return RR_STOP_PROCESSING_AND_DEALLOCATE;
	}

	return RR_CONTINUE_PROCESSING;
}

PluginReceiveResult RakVoice::OnReceiveNetworkThread(Packet *packet)
{
	if (packet == nullptr || packet->length == 0)
	{
		return RR_CONTINUE_PROCESSING;
	}

	// Decoded here rather than in OnReceive, so a listener keeps hearing while Receive() waits.
	if (networkThreadCodec && !relayHost)
	{
		if (packet->data[0] == ID_RAKVOICE_DATA)
		{
			std::lock_guard<std::recursive_mutex> lock(codecMutex);
			OnVoiceData(packet);
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
		if (packet->data[0] == ID_RAKVOICE_RELAY_DATA)
		{
			std::lock_guard<std::recursive_mutex> lock(codecMutex);
			OnRelayVoiceData(packet);
			return RR_STOP_PROCESSING_AND_DEALLOCATE;
		}
	}

	if (!relayHost || packet->data[0] != ID_RAKVOICE_RELAY_DATA)
	{
		return RR_CONTINUE_PROCESSING;
	}

	relayFrameHandlerMutex.Lock();
	// Re-checked under the lock: SetRelayHost(nullptr) may have run since the test above.
	if (!relayFrameHandler)
	{
		relayFrameHandlerMutex.Unlock();
		return RR_CONTINUE_PROCESSING;
	}
	relayThread = std::this_thread::get_id();
	relayFrameHandler(packet);
	relayThread = std::thread::id();
	if (hasPendingRelay)
	{
		relayHost = static_cast<bool>(pendingRelay);
		relayFrameHandler = std::move(pendingRelay);
		pendingRelay = nullptr;
		hasPendingRelay = false;
	}
	relayFrameHandlerMutex.Unlock();
	return RR_STOP_PROCESSING_AND_DEALLOCATE;
}

void RakVoice::OnClosedConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID, PI2_LostConnectionReason lostConnectionReason)
{
	{
		std::lock_guard<std::mutex> budgetLock(relayBudgetMutex);
		relayBudgets.erase(rakNetGUID.g);
	}
	{
		std::lock_guard<std::mutex> batchLock(relayBatchMutex);
		relayBatches.erase(rakNetGUID.g);
	}
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	(void) systemAddress;

	if (lostConnectionReason == LCR_CLOSED_BY_USER)
	{
		CloseVoiceChannel(rakNetGUID);
	}
	else
	{
		FreeChannelMemory(rakNetGUID);
	}
}

void RakVoice::OnOpenChannelRequest(Packet *packet)
{
	if (HasVoiceChannel(packet->guid))
	{
		return;
	}

	if (bufferedOutput == nullptr)
	{
		return;
	}

	OpenChannel(packet);

	MafiaNet::BitStream out;
	out.Write((unsigned char) ID_RAKVOICE_OPEN_CHANNEL_REPLY);
	out.Write((int32_t) sampleRate);
	SendUnified(&out, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, controlOrderingChannel, packet->systemAddress, false);
}

void RakVoice::OnOpenChannelReply(Packet *packet)
{
	if (HasVoiceChannel(packet->guid))
	{
		return;
	}

	// Same guard as OnOpenChannelRequest. Without it an unsolicited reply opens a
	// channel on an uninitialised instance, where bufferSizeBytes is 0 and the rings
	// below are allocated empty. Off the relay path the encoder create would fail
	// first and bail, but a decode-only relay channel skips that create entirely.
	if (bufferedOutput == nullptr)
	{
		return;
	}

	OpenChannel(packet);
}

void RakVoice::OpenChannel(Packet *packet)
{
	MafiaNet::BitStream in(packet->data, packet->length, false);
	in.IgnoreBits(8);

	FreeChannelMemory(packet->guid);

	VoiceChannel *channel = new VoiceChannel;
	channel->guid = packet->guid;
	channel->isSendingVoiceData = false;

	// A truncated packet leaves newSampleRate indeterminate, so the read is checked
	// rather than assumed. Both this and the range check below reject silently: the
	// value arrives from a remote peer, and RakAssert is a real assert() in debug
	// builds, so asserting on it hands any peer a way to abort a debug server.
	int newSampleRate = 0;
	if (in.Read(newSampleRate) == false)
	{
		delete channel;
		return;
	}
	channel->remoteSampleRate = newSampleRate;

	if (newSampleRate != 8000 && newSampleRate != 16000 && newSampleRate != 24000 && newSampleRate != 48000)
	{
		delete channel;
		return;
	}

	// In relay mode every channel except the self-keyed one is a remote talker we only ever
	// decode, so it needs no encoder and no denoiser. Always false off the relay path, which
	// keeps the non-relay lifecycle unchanged.
	const bool decodeOnly = relayMode && rakPeerInterface != nullptr && packet->guid != rakPeerInterface->GetMyGUID();
	// Kept with the channel: relay mode may be off, or the plugin detached, by the time it closes.
	channel->encoderOnly = relayMode && rakPeerInterface != nullptr && !decodeOnly;

	// Create Opus encoder
	int error = OPUS_OK;
	channel->encoder = nullptr;
	if (decodeOnly == false)
	{
		channel->encoder = opus_encoder_create(sampleRate, 1, OPUS_APPLICATION_VOIP, &error);
		if (error != OPUS_OK || channel->encoder == nullptr)
		{
			RakAssert(0);
			delete channel;
			return;
		}
	}

	// Create Opus decoder (using remote sample rate)
	channel->decoder = opus_decoder_create(channel->remoteSampleRate, 1, &error);
	if (error != OPUS_OK || channel->decoder == nullptr)
	{
		if (channel->encoder)
		{
			opus_encoder_destroy(channel->encoder);
		}
		RakAssert(0);
		delete channel;
		return;
	}

	// Configure encoder
	if (channel->encoder)
	{
		opus_encoder_ctl(channel->encoder, OPUS_SET_VBR(defaultVBRState ? 1 : 0));
		opus_encoder_ctl(channel->encoder, OPUS_SET_DTX(defaultVADState ? 1 : 0));
		opus_encoder_ctl(channel->encoder, OPUS_SET_SIGNAL(defaultSignalType));
		if (defaultBitrate > 0)
		{
			opus_encoder_ctl(channel->encoder, OPUS_SET_BITRATE(defaultBitrate));
		}
		if (defaultComplexity >= 0)
		{
			opus_encoder_ctl(channel->encoder, OPUS_SET_COMPLEXITY(defaultComplexity));
		}

		// In-band FEC: every frame carries a low-bitrate copy of the one before, which
		// DecodeIntoChannel's receiver decodes when that one never arrives.
		opus_encoder_ctl(channel->encoder, OPUS_SET_INBAND_FEC(1));
		opus_encoder_ctl(channel->encoder, OPUS_SET_PACKET_LOSS_PERC(RAKVOICE_FEC_LOSS_PERCENT));
	}

	// Create RNNoise denoiser (only works well at 48kHz)
	channel->denoiser = decodeOnly ? nullptr : rnnoise_create(nullptr);

	// Calculate frame sizes
	channel->frameSizeSamples = GetFrameSizeSamples(sampleRate);
	channel->maxPacketBytes = MAX_OPUS_PACKET_SIZE;

	// Allocate buffers
	channel->outgoingBuffer = (char *) std::malloc(bufferSizeBytes * FRAME_OUTGOING_BUFFER_COUNT);
	channel->outgoingReadIndex = 0;
	channel->outgoingWriteIndex = 0;
	channel->bufferOutput = true;
	channel->outgoingMessageNumber = 0;
	channel->copiedOutgoingBufferToBufferedOutput = false;

	channel->incomingBuffer = (char *) std::malloc(bufferSizeBytes * FRAME_INCOMING_BUFFER_COUNT);
	channel->incomingReadIndex = 0;
	channel->incomingWriteIndex = 0;
	channel->lastSend = 0;
	// Stamped now, not 0: a channel that has never decoded must not be reaped on the very
	// next Update() call.
	channel->lastDecode = MafiaNet::GetTimeMS();
	channel->incomingMessageNumber = 0;
	channel->incomingSeeded = false;
	channel->speaking = false;
	channel->lastEmit = 0;
	for (unsigned slot = 0; slot < RAKVOICE_REORDER_WINDOW; slot++)
	{
		channel->held[slot].valid = false;
	}

	bool objectExists;
	const unsigned insertAt = FindVoiceChannel(packet->guid, &objectExists);
	// FreeChannelMemory above removed any channel with this guid.
	RakAssert(objectExists == false);
	voiceChannels.insert(voiceChannels.begin() + insertAt, channel);
	if (channelHandler && !channel->encoderOnly)
	{
		channelHandler(packet->guid, true);
	}
}

void RakVoice::SetVAD(bool enable)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	defaultVADState = enable;
	for (unsigned int index = 0; index < voiceChannels.size(); index++)
	{
		// Decode-only relay channels have no encoder.
		if (voiceChannels[index]->encoder == nullptr)
		{
			continue;
		}
		opus_encoder_ctl(voiceChannels[index]->encoder, OPUS_SET_DTX(enable ? 1 : 0));
	}
}

void RakVoice::SetNoiseFilter(bool enable)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	defaultDENOISEState = enable;
}

void RakVoice::SetEncoderBitrate(int bitsPerSecond)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	defaultBitrate = bitsPerSecond;
	for (unsigned int index = 0; index < voiceChannels.size(); index++)
	{
		// Decode-only relay channels have no encoder.
		if (voiceChannels[index]->encoder == nullptr)
		{
			continue;
		}
		if (bitsPerSecond > 0)
		{
			opus_encoder_ctl(voiceChannels[index]->encoder, OPUS_SET_BITRATE(bitsPerSecond));
		}
	}
}

void RakVoice::SetEncoderComplexity(int complexity)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	// Opus rejects values above 10; clamp so a caller asking for "best" gets it.
	defaultComplexity = complexity > 10 ? 10 : complexity;
	for (unsigned int index = 0; index < voiceChannels.size(); index++)
	{
		// Decode-only relay channels have no encoder.
		if (voiceChannels[index]->encoder == nullptr)
		{
			continue;
		}
		if (defaultComplexity >= 0)
		{
			opus_encoder_ctl(voiceChannels[index]->encoder, OPUS_SET_COMPLEXITY(defaultComplexity));
		}
	}
}

void RakVoice::SetVBR(bool enable)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	defaultVBRState = enable;
	for (unsigned int index = 0; index < voiceChannels.size(); index++)
	{
		// Decode-only relay channels have no encoder.
		if (voiceChannels[index]->encoder == nullptr)
		{
			continue;
		}
		opus_encoder_ctl(voiceChannels[index]->encoder, OPUS_SET_VBR(enable ? 1 : 0));
	}
}

void RakVoice::SetSignalType(int signalType)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	defaultSignalType = signalType;
	for (unsigned int index = 0; index < voiceChannels.size(); index++)
	{
		// Decode-only relay channels have no encoder.
		if (voiceChannels[index]->encoder == nullptr)
		{
			continue;
		}
		opus_encoder_ctl(voiceChannels[index]->encoder, OPUS_SET_SIGNAL(signalType));
	}
}

bool RakVoice::IsVADActive(void)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	return defaultVADState;
}

bool RakVoice::IsNoiseFilterActive()
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	return defaultDENOISEState;
}

bool RakVoice::IsVBRActive()
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	return defaultVBRState;
}

void RakVoice::FreeChannelMemory(RakNetGUID recipient)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	bool objectExists;
	unsigned index;
	index = FindVoiceChannel(recipient, &objectExists);

	if (objectExists)
	{
		FreeChannelMemory(index, true);
	}
}

void RakVoice::FreeChannelMemory(unsigned index, bool removeIndex)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	VoiceChannel *channel;
	channel = voiceChannels[index];

	if (channel->encoder)
	{
		opus_encoder_destroy(channel->encoder);
	}
	if (channel->decoder)
	{
		opus_decoder_destroy(channel->decoder);
	}
	if (channel->denoiser)
	{
		rnnoise_destroy(channel->denoiser);
	}

	std::free(channel->incomingBuffer);
	std::free(channel->outgoingBuffer);
	const RakNetGUID guid = channel->guid;
	const bool speaking = channel->speaking, encoderOnly = channel->encoderOnly;
	delete channel;

	if (removeIndex)
	{
		voiceChannels.erase(voiceChannels.begin() + index);
	}
	// Once the channel is gone, so the handlers find the list as it is.
	if (speaking)
	{
		speakingHandler(guid, false);
	}
	if (channelHandler && !encoderOnly)
	{
		channelHandler(guid, false);
	}
}

void RakVoice::OnVoiceData(Packet *packet)
{
	bool objectExists;
	unsigned index;
	unsigned short packetMessageNumber;
	static const int headerSize = sizeof(unsigned char) + sizeof(unsigned short);

	// A packet shorter than the header would read past the buffer here, and the
	// payload length below would underflow to a huge unsigned value that reaches
	// opus_decode. Remote-triggerable, so it is checked before anything else.
	if (packet->length <= (unsigned) headerSize)
	{
		return;
	}

	index = FindVoiceChannel(packet->guid, &objectExists);
	if (objectExists)
	{
		memcpy(&packetMessageNumber, packet->data + 1, sizeof(unsigned short));

		DecodeIntoChannel(voiceChannels[index], packetMessageNumber,
		                  packet->data + headerSize, packet->length - headerSize);
	}
}

void RakVoice::DecodeIntoChannel(VoiceChannel *channel, unsigned short packetMessageNumber,
                                 const unsigned char *payload, unsigned payloadLength)
{
	const MafiaNet::TimeMS now = MafiaNet::GetTimeMS();

	if (payloadLength == 0 || payloadLength > RAKVOICE_MAX_FRAME_PAYLOAD)
	{
		return;
	}

	// Only now: what is refused above is neither speech nor a reason to keep a relay speaker's decoder.
	channel->lastDecode = now;

	if (speakingHandler && !channel->speaking)
	{
		channel->speaking = true;
		speakingHandler(channel->guid, true);
	}

	// The first frame heard defines where the stream is. Seeding from zero instead would read
	// every frame of a sender whose counter has passed 32767 as late, and drop them all.
	if (channel->incomingSeeded == false)
	{
		channel->incomingSeeded = true;
		channel->incomingMessageNumber = packetMessageNumber;
	}

	// Intentional overflow for sequence handling
	const unsigned short ahead = packetMessageNumber - channel->incomingMessageNumber;

	// Already decoded or concealed.
	if (ahead > ((unsigned short) -1) / 2)
	{
		return;
	}

	// Too far ahead to be a reordering: the stream moved on while we were not hearing it.
	// Nothing held can still be played in order, so start again from this frame.
	if (ahead >= RAKVOICE_REORDER_WINDOW)
	{
		for (unsigned slot = 0; slot < RAKVOICE_REORDER_WINDOW; slot++)
		{
			channel->held[slot].valid = false;
		}
		opus_decoder_ctl(channel->decoder, OPUS_RESET_STATE);
		channel->incomingMessageNumber = packetMessageNumber;
	}

	if (packetMessageNumber == channel->incomingMessageNumber)
	{
		DecodeFrame(channel, payload, payloadLength, false);
		channel->incomingMessageNumber++;
		channel->lastEmit = now;
		DrainHeldFrames(channel, now);
		return;
	}

	VoiceChannel::HeldFrame &slot = channel->held[packetMessageNumber % RAKVOICE_REORDER_WINDOW];
	if (slot.valid && slot.sequence == packetMessageNumber)
	{
		return;
	}

	slot.valid = true;
	slot.sequence = packetMessageNumber;
	slot.bytes = (unsigned short) payloadLength;
	slot.arrival = now;
	memcpy(slot.payload, payload, payloadLength);

	SettleHeldFrames(channel, now);
}

void RakVoice::DrainHeldFrames(VoiceChannel *channel, MafiaNet::TimeMS now)
{
	for (;;)
	{
		VoiceChannel::HeldFrame &slot = channel->held[channel->incomingMessageNumber % RAKVOICE_REORDER_WINDOW];
		if (slot.valid == false || slot.sequence != channel->incomingMessageNumber)
		{
			return;
		}

		slot.valid = false;
		DecodeFrame(channel, slot.payload, slot.bytes, false);
		channel->incomingMessageNumber++;
		channel->lastEmit = now;
	}
}

void RakVoice::SettleHeldFrames(VoiceChannel *channel, MafiaNet::TimeMS now)
{
	if (channel->decoder == nullptr)
	{
		return;
	}

	for (;;)
	{
		// The nearest held frame bounds the gap; the oldest decides whether its wait is up.
		unsigned short gap = RAKVOICE_REORDER_WINDOW;
		unsigned held = 0;
		unsigned nearest = 0;
		MafiaNet::TimeMS oldest = now;
		for (unsigned index = 0; index < RAKVOICE_REORDER_WINDOW; index++)
		{
			const VoiceChannel::HeldFrame &slot = channel->held[index];
			if (slot.valid == false)
			{
				continue;
			}

			held++;
			const unsigned short ahead = slot.sequence - channel->incomingMessageNumber;
			if (ahead < gap)
			{
				gap = ahead;
				nearest = index;
			}
			if (slot.arrival < oldest)
			{
				oldest = slot.arrival;
			}
		}

		if (held == 0)
		{
			return;
		}

		if (held < RAKVOICE_REORDER_MAX_HELD && now - oldest < RAKVOICE_REORDER_WAIT_MS)
		{
			return;
		}

		// The missing frames are filled in place, so everything after them keeps its timing.
		// In time they are extrapolated from the audio before; late, they are silence and the
		// decoder starts clean, since what it would extrapolate from may be a word the listener
		// heard cut off. The frame right before the held one is rebuilt from that frame's
		// in-band FEC either way: that is the real audio, not a guess. A gap longer than the
		// run allowed is filled up to it and the rest is skipped.
		const bool inTime = now - channel->lastEmit <= RAKVOICE_CONCEAL_WINDOW_MS;
		const bool whole = gap <= RAKVOICE_MAX_CONCEALED_FRAMES;
		const unsigned filled = whole ? gap - 1u : RAKVOICE_MAX_CONCEALED_FRAMES;

		if (inTime == false)
		{
			opus_decoder_ctl(channel->decoder, OPUS_RESET_STATE);
		}

		for (unsigned i = 0; i < filled; i++)
		{
			if (inTime)
			{
				DecodeFrame(channel, nullptr, 0, false);
			}
			else
			{
				WriteSilenceToChannel(channel);
			}
		}

		if (whole)
		{
			const VoiceChannel::HeldFrame &next = channel->held[nearest];
			DecodeFrame(channel, next.payload, next.bytes, true);
		}
		else
		{
			opus_decoder_ctl(channel->decoder, OPUS_RESET_STATE);
		}

		channel->incomingMessageNumber += gap;
		channel->lastEmit = now;
		DrainHeldFrames(channel, now);
	}
}

void RakVoice::WriteSilenceToChannel(VoiceChannel *channel)
{
	short silence[960 * 2] = {};
	WriteOutputToChannel(channel, (char *) silence, GetFrameSizeSamples(channel->remoteSampleRate) * SAMPLESIZE);
}

void RakVoice::DecodeFrame(VoiceChannel *channel, const unsigned char *payload, unsigned payloadLength, bool fec)
{
	short decodedBuffer[960 * 2]; // Max frame size for 48kHz
	const int decodedFrameSize = GetFrameSizeSamples(channel->remoteSampleRate);

	int samples = opus_decode(channel->decoder, payload, (opus_int32) payloadLength, decodedBuffer, decodedFrameSize, fec ? 1 : 0);

	// A frame the codec rejects is concealed rather than dropped, so the stream keeps its length
	// and the frames after it stay where they belong.
	if (samples <= 0 && payload != nullptr)
	{
		samples = opus_decode(channel->decoder, nullptr, 0, decodedBuffer, decodedFrameSize, 0);
	}

	if (samples > 0)
	{
		WriteOutputToChannel(channel, (char *) decodedBuffer, samples * SAMPLESIZE);
	}
}

int RakVoice::EncodeFrame(VoiceChannel *channel, short *samples, unsigned char *out, int capacity)
{
	int encodedBytes = opus_encode(channel->encoder, samples, channel->frameSizeSamples, out, (opus_int32) capacity);
	if (encodedBytes < 0)
	{
		return 0;
	}

	if (defaultVADState == false)
	{
		return encodedBytes;
	}

	// DTX: a packet this small is a DTX packet, carrying nothing to play.
	if (encodedBytes <= 2)
	{
		return 0;
	}

	// Still in DTX, yet a whole frame: Opus codes one every 400ms of silence to refresh the far
	// end's comfort noise. The receiver here never runs comfort-noise generation -- it cannot
	// tell DTX from the talker stopping -- so that frame arrives alone and plays as an isolated
	// burst of noise in the middle of the silence.
	opus_int32 inDtx = 0;
	if (opus_encoder_ctl(channel->encoder, OPUS_GET_IN_DTX(&inDtx)) == OPUS_OK && inDtx != 0)
	{
		return 0;
	}

	return encodedBytes;
}

VoiceChannel *RakVoice::GetOrCreateChannel(RakNetGUID origin)
{
	bool objectExists;
	unsigned index = FindVoiceChannel(origin, &objectExists);
	if (objectExists)
	{
		return voiceChannels[index];
	}

	if (IsInitialized() == false)
	{
		return nullptr;
	}

	// Each new origin costs a decoder plus two bufferSizeBytes*100 rings. Without a
	// cap, fabricated origins -- from a compromised host, or a sender spoofing them --
	// drive unbounded allocation held for RAKVOICE_RELAY_CHANNEL_TIMEOUT_MS.
	if (voiceChannels.size() >= RAKVOICE_MAX_RELAY_SPEAKERS)
	{
		return nullptr;
	}

	// Application decode cap, on top of that memory backstop. Counted excluding the
	// self-keyed encoder channel, so a caller asking for N decoders gets N.
	if (maxDecodedSpeakers != 0 && CountRelaySpeakers() >= maxDecodedSpeakers)
	{
		// Prefer the speaker who has gone quiet longest over refusing the newcomer outright,
		// so decoders follow whoever is actually talking. Refuses only when every current
		// speaker is still active, which is also what stops decoder churn.
		if (EvictIdlestRelaySpeaker(MafiaNet::GetTimeMS()) == false)
		{
			return nullptr;
		}
	}

	// Lazily allocate a decoder the first time we hear from this speaker. Relay speakers are
	// peers of the server rather than of us, so OnClosedConnection never fires for them;
	// they are freed only by the RAKVOICE_RELAY_CHANNEL_TIMEOUT_MS reap in Update().
	// OpenChannel() parses the remote sample rate out of the packet body, so synthesise the
	// same layout RequestVoiceChannel() would have produced, using our own sample rate.
	Packet synthetic;
	MafiaNet::BitStream out;
	out.Write((unsigned char) ID_RAKVOICE_OPEN_CHANNEL_REQUEST);
	out.Write((int32_t) sampleRate);
	synthetic.data = out.GetData();
	synthetic.length = out.GetNumberOfBytesUsed();
	synthetic.systemAddress = MafiaNet::UNASSIGNED_SYSTEM_ADDRESS;
	synthetic.guid = origin;
	OpenChannel(&synthetic);

	index = FindVoiceChannel(origin, &objectExists);
	return objectExists ? voiceChannels[index] : nullptr;
}

void RakVoice::OnRelayVoiceData(Packet *packet)
{
	if (packet->length <= RAKVOICE_RELAY_OFFSET_VERSION)
	{
		return;
	}

	if (packet->data[RAKVOICE_RELAY_OFFSET_VERSION] != RAKVOICE_RELAY_BATCH_VERSION)
	{
		OnRelayFrameBytes(packet->data, packet->length);
		return;
	}

	// A batch (SetRelayBatching): each frame as it would have come alone. A length running past
	// the end ends the batch; a frame that is not a plain version 1 frame (a batch inside a batch
	// among them) is skipped.
	// More frames than a full batch of the smallest frames can hold is not a batch a relay host built.
	const unsigned maxFrames = RAKVOICE_RELAY_BATCH_MAX_BYTES / (sizeof(uint16_t) + RAKVOICE_RELAY_HEADER_SIZE + 1);
	unsigned frames = 0;
	unsigned offset = RAKVOICE_RELAY_BATCH_HEADER_SIZE;
	while (offset + sizeof(uint16_t) <= packet->length && frames++ < maxFrames)
	{
		uint16_t frameLength;
		memcpy(&frameLength, packet->data + offset, sizeof(uint16_t));
		offset += sizeof(uint16_t);
		if (frameLength > packet->length - offset)
		{
			return;
		}
		const unsigned char *frame = packet->data + offset;
		if (frameLength > RAKVOICE_RELAY_HEADER_SIZE && frame[0] == ID_RAKVOICE_RELAY_DATA)
		{
			OnRelayFrameBytes(frame, frameLength);
		}
		offset += frameLength;
	}
}

void RakVoice::OnRelayFrameBytes(const unsigned char *data, unsigned length)
{
	if (length <= RAKVOICE_RELAY_HEADER_SIZE)
	{
		return;
	}

	// Unknown wire format: drop silently and early, before reading any other field.
	if (data[RAKVOICE_RELAY_OFFSET_VERSION] != RAKVOICE_RELAY_FORMAT_VERSION)
	{
		return;
	}

	RakNetGUID origin = ReadRelayOriginBytes(data, length);
	if (origin == UNASSIGNED_RAKNET_GUID || origin == rakPeerInterface->GetMyGUID())
	{
		return;
	}

	VoiceChannel *channel = GetOrCreateChannel(origin);
	if (channel == nullptr)
	{
		return;
	}

	// Reuse the existing decode path by handing it the payload in the same shape the
	// non-relay decoder gets, keyed on the channel we just resolved.
	unsigned short packetMessageNumber;
	memcpy(&packetMessageNumber, data + RAKVOICE_RELAY_OFFSET_SEQUENCE, sizeof(unsigned short));

	DecodeIntoChannel(channel, packetMessageNumber, data + RAKVOICE_RELAY_HEADER_SIZE, length - RAKVOICE_RELAY_HEADER_SIZE);
}

bool RakVoice::ReceiveFrameFrom(RakNetGUID origin, void *out)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	bool objectExists;
	unsigned index = FindVoiceChannel(origin, &objectExists);
	if (!objectExists)
	{
		return false;
	}

	VoiceChannel *channel = voiceChannels[index];
	unsigned totalBufferSize = bufferSizeBytes * FRAME_INCOMING_BUFFER_COUNT;

	unsigned available = (channel->incomingWriteIndex >= channel->incomingReadIndex)
	                         ? channel->incomingWriteIndex - channel->incomingReadIndex
	                         : totalBufferSize - channel->incomingReadIndex + channel->incomingWriteIndex;

	if (available < bufferSizeBytes)
	{
		return false;
	}

	char *dst = (char *) out;
	unsigned firstChunk = totalBufferSize - channel->incomingReadIndex;
	if (firstChunk >= bufferSizeBytes)
	{
		memcpy(dst, channel->incomingBuffer + channel->incomingReadIndex, bufferSizeBytes);
	}
	else
	{
		memcpy(dst, channel->incomingBuffer + channel->incomingReadIndex, firstChunk);
		memcpy(dst + firstChunk, channel->incomingBuffer, bufferSizeBytes - firstChunk);
	}

	channel->incomingReadIndex += bufferSizeBytes;
	if (channel->incomingReadIndex >= totalBufferSize)
	{
		channel->incomingReadIndex -= totalBufferSize;
	}

	return true;
}

void RakVoice::GetActiveSpeakers(std::vector<RakNetGUID> &out)
{
	std::lock_guard<std::recursive_mutex> lock(codecMutex);
	// The self-keyed channel holds outgoing encoder state in relay mode, not a remote
	// talker, so it is never reported as a speaker.
	RakNetGUID self = rakPeerInterface != nullptr ? rakPeerInterface->GetMyGUID() : UNASSIGNED_RAKNET_GUID;

	out.clear();
	for (const VoiceChannel *channel : voiceChannels)
	{
		if (channel->guid == self)
		{
			continue;
		}
		out.push_back(channel->guid);
	}
}

void RakVoice::WriteOutputToChannel(VoiceChannel *channel, char *dataToWrite, int bytesToWrite)
{
	if (speakerFrameHandler)
	{
		speakerFrameHandler(channel->guid, (const short *) dataToWrite, (unsigned) bytesToWrite / SAMPLESIZE);
		return;
	}

	unsigned totalBufferSize;
	unsigned remainingBufferSize;

	totalBufferSize = bufferSizeBytes * FRAME_INCOMING_BUFFER_COUNT;
	if (channel->incomingWriteIndex >= channel->incomingReadIndex)
	{
		remainingBufferSize = totalBufferSize - (channel->incomingWriteIndex - channel->incomingReadIndex);
	}
	else
	{
		remainingBufferSize = channel->incomingReadIndex - channel->incomingWriteIndex;
	}

	if (channel->incomingWriteIndex + bytesToWrite <= totalBufferSize)
	{
		memcpy(channel->incomingBuffer + channel->incomingWriteIndex, dataToWrite, bytesToWrite);
	}
	else
	{
		unsigned firstPart = totalBufferSize - channel->incomingWriteIndex;
		memcpy(channel->incomingBuffer + channel->incomingWriteIndex, dataToWrite, firstPart);
		memcpy(channel->incomingBuffer, dataToWrite + firstPart, bytesToWrite - firstPart);
	}
	channel->incomingWriteIndex = (channel->incomingWriteIndex + bytesToWrite) % totalBufferSize;

	if ((unsigned) bytesToWrite >= remainingBufferSize)
	{
		RakAssert(0); // Buffer overflow warning
		channel->incomingReadIndex += bufferSizeBytes;
		if (channel->incomingReadIndex >= totalBufferSize)
		{
			channel->incomingReadIndex -= totalBufferSize;
		}
	}
}
