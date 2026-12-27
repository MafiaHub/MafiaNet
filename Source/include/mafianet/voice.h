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

/// \file
/// \brief Voice compression and transmission interface using Opus codec

#ifndef __RAK_VOICE_H
#define __RAK_VOICE_H

#include "mafianet/types.h"
#include "mafianet/plugin_interface2.h"
#include "mafianet/native_types.h"
#include "mafianet/simple_mutex.h"

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

// Forward declarations for Opus and RNNoise
struct OpusEncoder;
struct OpusDecoder;
struct DenoiseState;

namespace MafiaNet
{

class RakPeerInterface;

// How many frames large to make the circular buffers in the VoiceChannel structure
#define FRAME_OUTGOING_BUFFER_COUNT 100
#define FRAME_INCOMING_BUFFER_COUNT 100

// Largest Opus packet we will ever produce or accept for a single frame.
// Exposed here (rather than only in voice.cpp) so a relay host can bound an
// inbound frame without duplicating the literal.
constexpr unsigned RAKVOICE_MAX_OPUS_PACKET_SIZE = 4000;

// Wire layout of an ID_RAKVOICE_RELAY_DATA frame:
// [id][format version][origin guid][channel id][sequence][opus payload]
// Single source of truth for both the writer (Update) and the readers
// (ReadRelayOrigin, OnRelayVoiceData). Every offset is derived from the one before
// it, so a layout change is a single edit here.
constexpr unsigned char RAKVOICE_RELAY_FORMAT_VERSION = 1;

constexpr unsigned RAKVOICE_RELAY_OFFSET_VERSION = sizeof(unsigned char);
constexpr unsigned RAKVOICE_RELAY_OFFSET_ORIGIN = RAKVOICE_RELAY_OFFSET_VERSION + sizeof(uint8_t);
constexpr unsigned RAKVOICE_RELAY_OFFSET_CHANNEL_ID = RAKVOICE_RELAY_OFFSET_ORIGIN + sizeof(uint64_t);
constexpr unsigned RAKVOICE_RELAY_OFFSET_SEQUENCE = RAKVOICE_RELAY_OFFSET_CHANNEL_ID + sizeof(uint16_t);
constexpr unsigned RAKVOICE_RELAY_HEADER_SIZE = RAKVOICE_RELAY_OFFSET_SEQUENCE + sizeof(unsigned short);

// A relay host may pack the frames it forwards to one listener into one datagram
// (SetRelayBatching): the same ID_RAKVOICE_RELAY_DATA id, format version 2, then for each frame
// a uint16_t length and the frame exactly as it is relayed alone (format version 1, header
// included). A listener that only knows version 1 drops a batch whole, as any unknown format.
constexpr unsigned char RAKVOICE_RELAY_BATCH_VERSION = 2;
#define RAKVOICE_HAS_RELAY_BATCHING 1
constexpr unsigned RAKVOICE_RELAY_BATCH_HEADER_SIZE = 2 * sizeof(unsigned char);
// Frame bytes (lengths included) a batch carries at most: one datagram on any path RakNet uses.
// A frame too large to share one goes alone, as without batching.
constexpr unsigned RAKVOICE_RELAY_BATCH_MAX_BYTES = 1100;

// Hard ceiling on concurrent relay speakers. Each costs a decoder plus two
// bufferSizeBytes*100 rings, so without a bound a stream of fabricated origin GUIDs
// drives unbounded allocation. Sized as a memory backstop rather than an application
// policy -- callers wanting fewer simultaneous speakers should cap above this layer,
// where they can choose which speakers to keep.
constexpr unsigned RAKVOICE_MAX_RELAY_SPEAKERS = 32;

// How long a relay speaker must have gone undecoded before a newly-heard speaker may take
// its decoder, once SetMaxDecodedSpeakers' cap is reached. Without an idle requirement a
// steady stream of talkers past the cap would create and destroy a decoder every frame,
// which costs far more than the decode it was meant to avoid. Well under the client-side
// silence timeout, so a slot frees up before the application has given up on the speaker.
constexpr MafiaNet::TimeMS RAKVOICE_RELAY_EVICT_IDLE_MS = 200;

// Codec-level backstop for reaping relay speakers we have stopped hearing from.
// Relay speakers are peers of the server, not of us, so OnClosedConnection never fires
// for them and nothing else would ever free their channels. Deliberately much longer
// than the speaker timeout the client layer applies on top, so the two do not fight.
constexpr MafiaNet::TimeMS RAKVOICE_RELAY_CHANNEL_TIMEOUT_MS = 30000;

// How long after the last frame heard from a speaker SetSpeakingHandler() is told they stopped.
// Past the gaps jitter and a few lost frames leave in speech.
constexpr MafiaNet::TimeMS RAKVOICE_SPEAKING_HOLD_MS = 300;

// --- Receive ordering (DecodeIntoChannel) -------------------------------------------------
//
// Voice frames travel unreliable, so they arrive out of order or not at all. Decoding each on
// arrival turns every reordering into a concealed frame followed by the real one discarded as
// late, and conceals a loss after a stall only once the next frame lands -- after the silence
// the stall already cost, as the decaying echo of the word before. So frames behind a gap are
// held briefly for the missing one, and a gap that stays open is filled in place: from the
// next frame's in-band FEC where it can be, by extrapolation while that still lands in time,
// and by silence once it would not.

// A frame held behind a gap waits this long for the missing one before the gap is settled.
// Short against any sensible playout depth, or the wait itself would run it dry.
constexpr MafiaNet::TimeMS RAKVOICE_REORDER_WAIT_MS = 40;

// Frames held behind a gap that settle it without waiting: Update() flushes two or three frames
// per datagram, so a fourth means a later datagram has already landed and the missing frame is
// lost rather than late.
constexpr unsigned RAKVOICE_REORDER_MAX_HELD = 4;

// How far ahead of the next expected frame one may land and still be held. Beyond it the stream
// is taken to have moved on, and ordering restarts from that frame.
constexpr unsigned RAKVOICE_REORDER_WINDOW = 16;

// Longest run of missing frames that is filled; the rest of a longer gap is skipped.
constexpr unsigned RAKVOICE_MAX_CONCEALED_FRAMES = 5;

// A gap settled later than this after the previous frame was decoded is filled with silence
// rather than extrapolated. By then the reader may well have run dry and played the gap as
// silence already, and an extrapolation played after that cut is the decaying echo of the
// word before it. The gap is still filled, not skipped: a reader that did not run dry would
// otherwise lose that much depth and run dry a moment later instead. Sized past the deepest
// playout buffer a reader should keep (~200ms) plus the reorder wait: anything shorter turns
// ordinary jitter into silence while the reader still had audio to play.
constexpr MafiaNet::TimeMS RAKVOICE_CONCEAL_WINDOW_MS = 250;

// Largest Opus packet one 20ms frame can produce (RFC 6716, 3.4). A held frame's storage.
constexpr unsigned RAKVOICE_MAX_FRAME_PAYLOAD = 1275;

// How long a voice frame may wait in a send queue -- the talker's to the relay host, the relay
// host's to each listener -- before it is dropped unsent. A frame later than this reaches a
// listener after the receive path has concealed its gap (RAKVOICE_REORDER_WAIT_MS) and would only
// add delay if it waited longer: on a congested connection the newest speech is what matters.
constexpr MafiaNet::TimeMS RAKVOICE_FRAME_LIFETIME_MS = 120;

// What a relay host forwards for any one talker, per second and in one burst, in relay message
// bytes. Twice what a 64 kbps voice stream needs, with its relay headers, so no encoder setting
// a talker would choose is cut; a modified client sending more cannot amplify itself through
// every listener's connection. SetRelayRateLimit() changes it.
constexpr unsigned RAKVOICE_RELAY_BYTES_PER_SECOND = 20000;
constexpr unsigned RAKVOICE_RELAY_BURST_BYTES = 10000;

// The loss rate the encoder plans its in-band FEC for. Each frame then carries a
// low-bitrate copy of the one before it, which the receiver decodes when that one is lost
// -- a real reconstruction rather than an extrapolation.
constexpr int RAKVOICE_FEC_LOSS_PERCENT = 10;

/// \internal
struct VoiceChannel
{
	RakNetGUID guid;
	OpusEncoder *encoder;
	OpusDecoder *decoder;
	DenoiseState *denoiser;
	unsigned int remoteSampleRate;

	// Frame sizes for Opus
	int frameSizeSamples;
	int maxPacketBytes;

	// Circular buffer of unencoded sound data read from the user.
	char *outgoingBuffer;
	// Index in bytes.
	// Write index points to the next byte to write to, which must be free.
	unsigned outgoingReadIndex, outgoingWriteIndex;
	bool isSendingVoiceData;
	bool bufferOutput;
	bool copiedOutgoingBufferToBufferedOutput;
	unsigned short outgoingMessageNumber;

	// Circular buffer of unencoded sound data to be passed to the user.
	char *incomingBuffer;
	unsigned incomingReadIndex, incomingWriteIndex;
	unsigned short incomingMessageNumber;

	MafiaNet::TimeMS lastSend;
	// When a frame of acceptable size last came for this channel. Drives the relay-mode reap in Update(), and the
	// end of speech for SetSpeakingHandler().
	MafiaNet::TimeMS lastDecode;

	// Receive ordering. incomingMessageNumber is the next frame expected; it is seeded from the
	// first frame heard, whatever its number, since the sender's counter has been running since
	// they joined.
	struct HeldFrame
	{
		bool valid;
		unsigned short sequence;
		unsigned short bytes;
		MafiaNet::TimeMS arrival;
		unsigned char payload[RAKVOICE_MAX_FRAME_PAYLOAD];
	};

	bool incomingSeeded;
	// SetSpeakingHandler() was told they speak. Kept up only while there is one.
	bool speaking;
	// The channel a relay-mode client keeps for its own encoder: not one with a peer, for SetChannelHandler().
	bool encoderOnly;
	// When a frame was last handed to the output, decoded or concealed.
	MafiaNet::TimeMS lastEmit;
	HeldFrame held[RAKVOICE_REORDER_WINDOW];
};

int VoiceChannelComp(const RakNetGUID &key, VoiceChannel *const &data);

/// Voice compression and transmission interface using Opus codec
class RAK_DLL_EXPORT RakVoice : public PluginInterface2
{
public:
	RakVoice();
	virtual ~RakVoice();

	// --------------------------------------------------------------------------------------------
	// User functions
	// --------------------------------------------------------------------------------------------

	/// \brief Starts RakVoice with Opus codec
	/// \param[in] sampleRate 8000, 16000, 24000, or 48000 (native Opus rates)
	/// \param[in] bufferSizeBytes How many bytes long inputBuffer and outputBuffer are in SendFrame and ReceiveFrame. Should be your sample size * the number of samples to encode at once.
	void Init(unsigned short sampleRate, unsigned bufferSizeBytes);

	/// \brief Enables or disables VAD (Voice Activity Detection) via Opus DTX
	/// Enabling VAD reduces bandwidth by not transmitting silence.
	/// \pre Only applies to encoder.
	/// \param[in] enable true to enable, false to disable. True by default
	void SetVAD(bool enable);

	/// \brief Enables or disables the RNNoise noise filter
	/// \pre Only applies to encoder.
	/// \param[in] enable true to enable, false to disable.
	void SetNoiseFilter(bool enable);

	/// \brief Enables or disables VBR (Variable Bitrate)
	/// VBR uses less bandwidth but more CPU if on.
	/// \pre Only applies to encoder.
	/// \param[in] enable true to enable VBR, false to disable
	void SetVBR(bool enable);

	/// \brief Sets the signal type hint for Opus encoder
	/// \param[in] signalType OPUS_SIGNAL_VOICE (default) or OPUS_SIGNAL_MUSIC
	void SetSignalType(int signalType);

	/// \brief Sets the target Opus encoder bitrate, in bits per second.
	/// Applied immediately to every open encoding channel and to channels opened
	/// later. Passing 0 leaves Opus at its own default for future channels; encoders
	/// already open keep whatever bitrate was last applied. Callers that care about
	/// bandwidth must set this: Opus otherwise picks a rate from the sample rate alone.
	/// \param[in] bitsPerSecond target bitrate, or 0 for the Opus default
	void SetEncoderBitrate(int bitsPerSecond);

	/// \brief Sets the Opus encoder complexity, from 0 (cheapest) to 10 (best quality).
	/// Lower complexity trades audio quality for encoder CPU, for example on a load-test bot
	/// or a low-end client. Applied immediately to every open encoding channel and to
	/// channels opened later. A value above 10 is clamped to 10. A negative value leaves
	/// Opus at its own default (9) for future channels; encoders already open keep the
	/// complexity last applied, as with SetEncoderBitrate(0). Until this is called,
	/// encoders use the Opus default.
	/// \param[in] complexity 0 to 10, or negative for the Opus default
	void SetEncoderComplexity(int complexity);

	/// \brief Returns current state of VAD (DTX).
	/// \return true if VAD is enabled, false otherwise
	bool IsVADActive(void);

	/// \brief Returns the current state of the noise filter
	/// \return true if the noise filter is active, false otherwise.
	bool IsNoiseFilterActive();

	/// \brief Returns the current state of VBR
	/// \return true if VBR is active, false otherwise.
	bool IsVBRActive();

	/// Shuts down RakVoice
	void Deinit(void);

	/// \brief Opens a channel to another connected system
	/// You will get ID_RAKVOICE_OPEN_CHANNEL_REPLY on success
	/// \param[in] recipient Which system to open a channel to
	void RequestVoiceChannel(RakNetGUID recipient);

	/// \brief Closes an existing voice channel.
	/// Other system will get ID_RAKVOICE_CLOSE_CHANNEL
	/// \param[in] recipient Which system to close a channel with
	void CloseVoiceChannel(RakNetGUID recipient);

	/// \brief Closes all existing voice channels
	/// Other systems will get ID_RAKVOICE_CLOSE_CHANNEL
	void CloseAllChannels(void);

	/// \brief Sends voice data to a system on an open channel
	/// \pre \a recipient must refer to a system with an open channel via RequestVoiceChannel
	/// \param[in] recipient The system to send voice data to
	/// \param[in] inputBuffer The voice data. The size of inputBuffer should be what was specified as bufferSizeBytes in Init
	bool SendFrame(RakNetGUID recipient, void *inputBuffer);

	/// \brief Returns if we are currently sending voice data
	/// \param[in] recipient Which system to check
	/// \return If we are sending voice data for the specified system
	bool IsSendingVoiceDataTo(RakNetGUID recipient);

	/// \brief Gets decoded voice data, from one or more remote senders
	/// \param[out] outputBuffer The voice data. The size of outputBuffer should be what was specified as bufferSizeBytes in Init
	void ReceiveFrame(void *outputBuffer);

	/// Returns the sample rate, as passed to Init
	/// \return the sample rate
	int GetSampleRate(void) const;

	/// Returns the buffer size in bytes, as passed to Init
	/// \return buffer size in bytes
	int GetBufferSizeBytes(void) const;

	/// Returns true or false, indicating if the object has been initialized
	/// \return true if initialized, false otherwise.
	bool IsInitialized(void) const;

	/// Returns the RakPeerInterface that the object is attached to.
	/// \return the respective RakPeerInterface, or nullptr if not attached.
	RakPeerInterface *GetRakPeerInterface(void) const;

	/// How many bytes are on the write buffer, waiting to be passed to a call to RakPeer::Send
	/// \param[in] guid The system to query, or UNASSIGNED_RAKNET_GUID for the sum of all channels.
	/// \return Number of bytes on the write buffer
	unsigned GetBufferedBytesToSend(RakNetGUID guid) const;

	/// How many bytes are on the read buffer, waiting to be passed to a call to ReceiveFrame
	/// \param[in] guid The system to query, or UNASSIGNED_RAKNET_GUID for the sum of all channels.
	/// \return Number of bytes on the read buffer.
	unsigned GetBufferedBytesToReturn(RakNetGUID guid) const;

	/// Enables/disables loopback mode
	/// \param[in] enabled true to enable, false to disable
	void SetLoopbackMode(bool enabled);

	/// Returns true or false, indicating if the loopback mode is enabled
	/// \return true if enabled, false otherwise.
	bool IsLoopbackMode(void) const;

	/// \brief Routes all outgoing frames through a relay server instead of directly to peers.
	/// In relay mode SendFrame() sends to the relay target and stamps our own GUID as the
	/// frame origin, and incoming frames are keyed by that origin rather than the sender.
	void SetRelayMode(bool enable);

	/// \brief Sets the server that relay-mode frames are sent to.
	void SetRelayTarget(RakNetGUID server);

	/// \brief Ordering channels for the relay-mode UnreliableSequenced frame send and the ReliableOrdered
	/// channel open/close control messages; both default to 0. Plain Unreliable sends (the relay host's
	/// forwarded frames, direct peer frames) carry no ordering channel and are unaffected.
	/// \return false, leaving both unchanged, if either value is outside 0..NUMBER_OF_ORDERED_STREAMS-1.
	bool SetOrderingChannels(char frameChannel, char controlChannel);

	/// \brief Makes this peer the relay host (the server), relaying with \a relay.
	/// A relay host never decodes. Each incoming ID_RAKVOICE_RELAY_DATA packet is handed to
	/// \a relay on RakPeer's network update thread and freed afterwards, so frames are forwarded
	/// even while the application's main thread is busy, and never reach Receive().
	/// \a relay typically picks recipients and calls RelayFrame(), which is safe there; it must
	/// not keep the packet, and whatever it reads must be safe to read from that thread. It can see
	/// a sender before the application has processed that sender's connection, and must never
	/// wait on a thread that may be inside SetRelayHost(), DetachPlugin() or Shutdown(), which
	/// wait for it.
	/// Pass nullptr to stop being a relay host. Once this returns, the previous \a relay is not
	/// running and will not be called again. Called from inside \a relay, the change takes
	/// effect as soon as that call returns.
	/// Distinct from SetRelayMode(), which is what a talking/listening client enables.
	void SetRelayHost(std::function<void(Packet *packet)> relay);

	/// \brief Forwards a received relay frame to a set of recipients without decoding it.
	/// The frame is queued once for all of them (RakPeerInterface::SendDatagramToMany), at
	/// Priority::Immediate so it does not wait behind what else is queued for a listener, and with
	/// the frame lifetime (SetFrameLifetime); a recipient whose path cannot carry the frame whole gets
	/// it split, in a send of its own with the same lifetime. A frame over its talker's budget (SetRelayRateLimit)
	/// is not forwarded. No codec state is touched.
	void RelayFrame(Packet *packet, const RakNetGUID *recipients, int count);

	/// \brief How long a voice frame may wait in a send queue before it is dropped unsent: the
	/// frames this peer sends as a talker, and those it forwards as a relay host. 0 leaves them to
	/// the connection's RakPeerInterface::SetUnreliableTimeout(). Defaults to RAKVOICE_FRAME_LIFETIME_MS.
	/// A frame too large for a path to carry whole (over about 500 bytes, on a path stepped down to
	/// MTU 576) is split (DatagramSendOptions::splitIfTooLarge): it keeps its lifetime until its first
	/// part is sent, and is delivered whole after that.
	void SetFrameLifetime(MafiaNet::TimeMS lifetimeMs);
	MafiaNet::TimeMS GetFrameLifetime(void) const;

	/// \brief Relay host: how much RelayFrame() forwards for any one talker, in relay message bytes
	/// per second, and how far it may run ahead of that rate. Frames past it are dropped and counted
	/// in GetRelayFramesOverBudget(). 0 for \a bytesPerSecond forwards everything. Defaults to
	/// RAKVOICE_RELAY_BYTES_PER_SECOND and RAKVOICE_RELAY_BURST_BYTES.
	void SetRelayRateLimit(unsigned bytesPerSecond, unsigned burstBytes);

	/// \brief Relay host: frames RelayFrame() dropped because their talker was over its budget.
	uint64_t GetRelayFramesOverBudget(void) const;

	/// \brief A relay host packs what it forwards to each listener into one datagram per
	/// \a maxDelayMs (see RAKVOICE_RELAY_BATCH_VERSION) instead of one datagram per frame.
	/// The network thread's cost follows the datagrams, so a crowd where each listener hears
	/// several talkers costs several times less, for at most \a maxDelayMs more latency. A
	/// batch also goes as soon as it is full. Every listener must read batches (this version or
	/// later). 0, the default, relays each frame alone.
	void SetRelayBatching(MafiaNet::TimeMS maxDelayMs);
	MafiaNet::TimeMS GetRelayBatching(void) const;
	/// Batches sent, and the frames they carried, since the relay host started. A batch of one
	/// frame goes as that frame alone (format version 1) and counts as a frame, not a batch.
	uint64_t GetRelayBatchesSent(void) const;
	uint64_t GetRelayBatchedFrames(void) const;

	/// \brief Reads the origin GUID out of an ID_RAKVOICE_RELAY_DATA packet.
	static RakNetGUID ReadRelayOrigin(Packet *packet);

	/// \brief Caps how many relay speakers may hold a decoder at once.
	/// This is the only place a decode bound can be applied: relay frames are decoded in
	/// OnReceive, inside RakPeer::Receive, so by the time the application sees anything the
	/// codec work is already done. An application-side speaker cap therefore bounds mixing,
	/// not CPU; this bounds CPU.
	/// When the cap is reached, a newly-heard speaker takes the decoder of whichever current
	/// speaker has been silent longest, provided it has been idle for at least
	/// RAKVOICE_RELAY_EVICT_IDLE_MS; otherwise its frame is dropped undecoded. That keeps
	/// active talkers decoding while still letting slots turn over as people move.
	/// \param[in] maxSpeakers concurrent decoders to allow, or 0 for no limit beyond the
	/// RAKVOICE_MAX_RELAY_SPEAKERS memory backstop. Clamped to that backstop.
	void SetMaxDecodedSpeakers(unsigned maxSpeakers);

	/// \brief Returns the cap set by SetMaxDecodedSpeakers, or 0 if unset.
	unsigned GetMaxDecodedSpeakers(void) const;

	/// \brief Stops ReceiveFrame() mixing speakers together, so each can be pulled separately.
	void SetPerSpeakerOutput(bool enable);

	/// \brief Pulls one decoded frame for a single speaker.
	/// \param[out] out Buffer of at least GetBufferSizeBytes() bytes.
	/// \return true if a frame was written, false if that speaker has no buffered audio.
	bool ReceiveFrameFrom(RakNetGUID origin, void *out);

	/// \brief Lists speakers that currently have a decoder allocated.
	void GetActiveSpeakers(std::vector<RakNetGUID> &out);

	/// \brief Runs the codec on RakPeer's network thread instead of inside Receive().
	/// When enabled, encoding and sending the frames SendFrame() buffers, decoding incoming
	/// frames, and the reorder timers all run on the network update thread, so voice keeps
	/// flowing while the application's main thread is busy. Every public method is then safe to
	/// call from any thread. Off by default: the codec runs inside Receive() as before.
	void SetNetworkThreadCodec(bool enable);

	/// \brief Hands each decoded frame straight to \a handler instead of buffering it for
	/// ReceiveFrameFrom() or ReceiveFrame(). Called on whichever thread decodes -- the network
	/// thread with SetNetworkThreadCodec(true) -- while RakVoice holds its codec lock, so it must
	/// return quickly, must not keep \a samples, and must not call SetSpeakerFrameHandler().
	/// On the network thread the rules of PluginInterface2::OnReceiveNetworkThread() also apply:
	/// AttachPlugin()/DetachPlugin() do nothing, Shutdown() must not be called, and it must never
	/// wait on a thread that may be inside DetachPlugin(), Shutdown() or a RakVoice method.
	/// Pass nullptr to buffer frames again.
	void SetSpeakerFrameHandler(std::function<void(RakNetGUID origin, const short *samples, unsigned sampleCount)> handler);

	/// \brief Tells \a handler when a voice channel with a peer opens (\a open true) or closes: asked for by
	/// either side, closed, lost with the connection, or reopened (a close, then an open). In relay mode, when a
	/// decoder is given to a speaker or taken back. The loopback channel's peer is UNASSIGNED_RAKNET_GUID.
	/// Called where the channel opens or closes, under the codec lock: on the thread that runs the codec, or on the
	/// one that called a method which opens or closes channels (CloseVoiceChannel(), Deinit(), SetLoopbackMode()).
	/// The rules of SetSpeakerFrameHandler() apply, it must not open or close channels, and it must not throw.
	/// Every change is reported, and a peer decides how often it opens and closes its own: keep the state, do not
	/// log each. Not called by the destructor. nullptr removes it.
	void SetChannelHandler(std::function<void(RakNetGUID peer, bool open)> handler);

	/// \brief Tells \a handler when a remote speaker starts (\a speaking true: their first frame) and stops
	/// (no frame for RAKVOICE_SPEAKING_HOLD_MS, or their channel closed), to light a talking icon. Speech is what
	/// the sender sends: with SetVAD(true) there, silence sends nothing. Called on the same threads
	/// and under the same rules as SetChannelHandler()'s. nullptr removes it.
	void SetSpeakingHandler(std::function<void(RakNetGUID speaker, bool speaking)> handler);

	// --------------------------------------------------------------------------------------------
	// Message handling functions
	// --------------------------------------------------------------------------------------------
	virtual void OnShutdown(void);
	virtual void OnDetach(void);
	virtual void Update(void);
	virtual void UpdateNetworkThread(void);
	virtual PluginReceiveResult OnReceive(Packet *packet);
	virtual PluginReceiveResult OnReceiveNetworkThread(Packet *packet);
	virtual void OnClosedConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID, PI2_LostConnectionReason lostConnectionReason);

protected:
	void OnOpenChannelRequest(Packet *packet);
	void OnOpenChannelReply(Packet *packet);
	virtual void OnVoiceData(Packet *packet);
	void OpenChannel(Packet *packet);
	void FreeChannelMemory(RakNetGUID recipient);
	void FreeChannelMemory(unsigned index, bool removeIndex);
	void WriteOutputToChannel(VoiceChannel *channel, char *dataToWrite, int bytesToWrite);
	void DecodeIntoChannel(VoiceChannel *channel, unsigned short packetMessageNumber,
	                       const unsigned char *payload, unsigned payloadLength);
	/// Decodes held frames that are next in line.
	void DrainHeldFrames(VoiceChannel *channel, MafiaNet::TimeMS now);
	/// Settles gaps whose wait is up by filling them in place.
	void SettleHeldFrames(VoiceChannel *channel, MafiaNet::TimeMS now);
	/// Writes one frame of silence into the channel's output.
	void WriteSilenceToChannel(VoiceChannel *channel);
	/// Decodes one frame into the channel's output; a null payload conceals one instead.
	void DecodeFrame(VoiceChannel *channel, const unsigned char *payload, unsigned payloadLength, bool fec);
	/// Encodes one frame of the channel's outgoing audio into `out`. Returns the payload size,
	/// or 0 for a frame that must not go on the wire -- an encoder error, or silence while VAD
	/// is on.
	int EncodeFrame(VoiceChannel *channel, short *samples, unsigned char *out, int capacity);
	VoiceChannel *GetOrCreateChannel(RakNetGUID origin);
	void OnRelayVoiceData(Packet *packet);
	/// Encodes, sends, reaps and settles: the body of Update(), on whichever thread owns the codec.
	void RunCodec(void);

	/// Relay speakers currently holding a decoder. Excludes the self-keyed channel, which in
	/// relay mode carries outgoing encoder state rather than a remote talker -- counting it
	/// would silently cost the caller one of the decoders it asked for.
	unsigned CountRelaySpeakers(void) const;

	/// Frees the decoder of the relay speaker silent longest, if it has been idle at least
	/// RAKVOICE_RELAY_EVICT_IDLE_MS. Returns true if a slot was freed.
	bool EvictIdlestRelaySpeaker(MafiaNet::TimeMS now);

	/// Takes \a bytes from \a talker's relay budget; false, taking nothing, if it does not hold them.
	bool TakeRelayBudget(RakNetGUID talker, unsigned bytes, MafiaNet::TimeMS now);

	/// Talkers with a relay budget; each goes with its connection.
	size_t CountRelayBudgets(void) const;

	/// Get frame size in samples for the given sample rate (20ms frames)
	static int GetFrameSizeSamples(int sampleRate);

	/// \internal Index of the channel keyed \a guid in voiceChannels, or of the slot it would
	/// be inserted at; \a objectExists says which.
	unsigned FindVoiceChannel(RakNetGUID guid, bool *objectExists) const;
	bool HasVoiceChannel(RakNetGUID guid) const;

	/// Open channels, sorted by guid (see VoiceChannelComp).
	std::vector<VoiceChannel *> voiceChannels;
	int32_t sampleRate;
	unsigned bufferSizeBytes;
	float *bufferedOutput;
	unsigned bufferedOutputCount;
	bool zeroBufferedOutput;
	bool defaultVADState;
	bool defaultDENOISEState;
	/// Target encoder bitrate in bits per second; 0 leaves Opus at its own default.
	int defaultBitrate;
	/// Encoder complexity, 0 to 10; negative leaves Opus at its own default.
	int defaultComplexity;
	bool defaultVBRState;
	int defaultSignalType;
	bool loopbackMode;
	bool relayMode;
	// Set together with relayFrameHandler; read on the network thread by OnReceiveNetworkThread.
	std::atomic<bool> relayHost;
	std::function<void(Packet *packet)> relayFrameHandler;
	MafiaNet::SimpleMutex relayFrameHandlerMutex;
	// The thread running relayFrameHandler, and a SetRelayHost() it made from inside: applied once
	// the handler returns, since replacing a std::function while it runs destroys it mid-call.
	std::atomic<std::thread::id> relayThread;
	std::function<void(Packet *packet)> pendingRelay;
	bool hasPendingRelay;
	bool perSpeakerOutput;
	// Read on the network thread by UpdateNetworkThread and OnReceiveNetworkThread.
	std::atomic<bool> networkThreadCodec;
	std::function<void(RakNetGUID origin, const short *samples, unsigned sampleCount)> speakerFrameHandler;
	/// Whether \a guid's channel is the one relay mode keeps for this peer's own encoder.
	std::function<void(RakNetGUID peer, bool open)> channelHandler;
	std::function<void(RakNetGUID speaker, bool speaking)> speakingHandler;
	// Guards the channels, their codecs and buffers, and speakerFrameHandler. Recursive because
	// the public entry points call one another (Deinit -> CloseAllChannels -> FreeChannelMemory).
	mutable std::recursive_mutex codecMutex;
	/// Concurrent relay decoders the application allows; 0 means only the memory backstop.
	unsigned maxDecodedSpeakers;
	RakNetGUID relayTarget;
	char frameOrderingChannel;
	char controlOrderingChannel;
	std::atomic<MafiaNet::TimeMS> frameLifetimeMs;

	// A talker's relay budget: a token bucket in bytes, refilled at relayBytesPerSecond.
	struct RelayBudget
	{
		double tokens;
		MafiaNet::TimeMS refilledAt;
	};

	// RelayFrame runs on the network thread and connections close on the user thread.
	mutable std::mutex relayBudgetMutex;
	std::unordered_map<uint64_t, RelayBudget> relayBudgets;
	unsigned relayBytesPerSecond;
	unsigned relayBurstBytes;
	uint64_t relayFramesOverBudget;

	// Relay batching (SetRelayBatching): one pending batch per listener, appended to by RelayFrame
	// and sent by UpdateNetworkThread, both on the network thread; the mutex covers a RelayFrame
	// made from another thread and OnClosedConnection.
	struct RelayBatch
	{
		std::vector<unsigned char> bytes;
		unsigned frames = 0;
		MafiaNet::TimeMS firstFrameAt = 0;
		MafiaNet::TimeMS lastUsedAt = 0;
	};

	// When a listener's batch got its first frame. Stale once that batch went early (full) or was dropped.
	struct WaitingBatch
	{
		uint64_t listener;
		MafiaNet::TimeMS firstFrameAt;
	};

	// A batch taken out under relayBatchMutex, sent once it is released.
	struct OutgoingBatch
	{
		uint64_t listener;
		std::vector<unsigned char> bytes;
		unsigned frames;
	};

	static void TakeRelayBatch(uint64_t listener, RelayBatch &batch, std::vector<OutgoingBatch> &out);
	void SendRelayBatches(std::vector<OutgoingBatch> &batches);
	void FlushRelayBatches(void);
	void ForgetIdleRelayListeners(MafiaNet::TimeMS now);
	void DropRelayBatches(void);
	void OnRelayFrameBytes(const unsigned char *data, unsigned length);
	static RakNetGUID ReadRelayOriginBytes(const unsigned char *data, unsigned length);
	std::atomic<MafiaNet::TimeMS> relayBatchDelayMs;
	// Set once batching was ever on: only then can a frame relayed alone have batches waiting ahead of it.
	std::atomic<bool> relayBatchingUsed{false};
	// Held by RelayFrame for its whole send, and by FlushRelayBatches around taking and sending batches.
	// Never taken by OnClosedConnection, so RakPeer may call it while a send holds this.
	std::mutex relayOrderMutex;
	std::mutex relayBatchMutex;
	std::unordered_map<uint64_t, RelayBatch> relayBatches;
	// Every batch that waits, oldest first: they all wait the same delay, so an update of the network thread looks at
	// those that are due and at one more, not at every listener. Under relayBatchMutex, as the two below.
	std::deque<WaitingBatch> relayBatchesWaiting;
	MafiaNet::TimeMS relayListenersSweptAt = 0;
	// Batches looked at by the network thread's updates: their cost, which must follow what is due.
	uint64_t relayBatchesExamined = 0;
	std::atomic<uint64_t> relayBatchesSent;
	std::atomic<uint64_t> relayBatchedFrames;
};

} // namespace MafiaNet

#endif
