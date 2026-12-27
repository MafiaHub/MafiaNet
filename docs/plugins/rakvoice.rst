RakVoice
========

RakVoice provides voice chat functionality for multiplayer games.

Overview
--------

RakVoice enables real-time voice communication between players using:

- **Opus codec** for high-quality, low-latency audio compression
- **RNNoise** for neural network-based noise suppression
- Voice Activity Detection (VAD) via Opus DTX
- Variable bitrate (VBR) encoding
- Low latency transmission with in-band FEC and packet loss concealment

RakVoice is built into the core MafiaNet library — no extra build option or
separate extension library is needed. Its codec dependencies (Opus, RNNoise)
are fetched and linked into the core library automatically at configure time.

Setup
-----

.. code-block:: cpp

   #include "mafianet/voice.h"

   MafiaNet::RakVoice rakVoice;
   peer->AttachPlugin(&rakVoice);

   // Initialize with sample rate and buffer size
   // Supported rates: 8000, 16000, 24000, 48000 Hz
   rakVoice.Init(48000, 960 * sizeof(short));  // 48kHz, 20ms frame

Opening Voice Channels
----------------------

.. code-block:: cpp

   // Request a voice channel with a connected peer
   rakVoice.RequestVoiceChannel(peerGUID);

   // Handle the response in your packet loop:
   // ID_RAKVOICE_OPEN_CHANNEL_REQUEST - incoming channel request
   // ID_RAKVOICE_OPEN_CHANNEL_REPLY - channel opened successfully

Sending Audio
-------------

.. code-block:: cpp

   // In your audio callback (e.g., from PortAudio)
   void AudioCallback(short* samples, int numSamples) {
       // Send audio to a specific peer
       rakVoice.SendFrame(peerGUID, samples);
   }

Receiving Audio
---------------

.. code-block:: cpp

   // In your audio playback callback
   void PlaybackCallback(short* outputBuffer, int numSamples) {
       // Get mixed audio from all channels
       rakVoice.ReceiveFrame(outputBuffer);
   }

Channel and Speaker Events
--------------------------

.. code-block:: cpp

   rakVoice.SetChannelHandler([](MafiaNet::RakNetGUID peer, bool open) {
       // The channel with this peer opened, or closed (by either side, or with the connection)
   });
   rakVoice.SetSpeakingHandler([](MafiaNet::RakNetGUID speaker, bool speaking) {
       // Their first frame, then RAKVOICE_SPEAKING_HOLD_MS (300 ms) without one: a talking icon
   });

In relay mode a channel opens when a speaker is given a decoder and closes when it is taken back. A speaker is
someone whose frames arrive: with VAD off at the sender, silence is sent too and they never stop speaking.

Both handlers run while RakVoice holds its lock, on the thread that runs the codec (the network thread with
``SetNetworkThreadCodec(true)``) or on the one that called ``CloseVoiceChannel()``, ``Deinit()`` or
``SetLoopbackMode()``: be ready for both. Return quickly, do not throw, do not open or close channels from them, and
do not set a handler. Every change is reported, so that what you show stays right, and a peer decides how often it
opens and closes its channel: keep the state rather than log each.
Without a speaking handler, nothing is tracked.

Configuration
-------------

.. code-block:: cpp

   // Enable/disable Voice Activity Detection: nothing is sent while the talker is
   // silent, comfort-noise refreshes included (reduces bandwidth on silence)
   rakVoice.SetVAD(true);  // Default: true

   // Enable/disable RNNoise noise suppression
   rakVoice.SetNoiseFilter(true);  // Default: true

   // Enable/disable Variable Bitrate (better quality/bandwidth ratio)
   rakVoice.SetVBR(true);  // Default: true

   // Set signal type hint for Opus encoder
   rakVoice.SetSignalType(OPUS_SIGNAL_VOICE);  // or OPUS_SIGNAL_MUSIC

   // Opus encoder complexity, 0 (cheapest) to 10. Lower trades quality for CPU,
   // e.g. on a load-test bot or a low-end client. Above 10 is clamped; negative
   // restores the Opus default (9) for channels opened later.
   rakVoice.SetEncoderComplexity(5);  // Default: not set (Opus default, 9)

Ordering Channels
-----------------

RakVoice sends on ordering channel 0 unless told otherwise. That is the channel most applications also use for their own sequenced stream, and voice traffic interferes with it in two ways: a frame that overtakes one of the application's sequenced messages makes the receiver discard that message as stale, and a lost open/close control message holds back every later sequenced message on the channel until it is retransmitted.

.. code-block:: cpp

   // Before Init(): frames on one channel, open/close control on another,
   // both away from anything the application sequences itself.
   if (!rakVoice.SetOrderingChannels(4, 5)) {
       // a value outside 0..NUMBER_OF_ORDERED_STREAMS-1 was rejected; both channels are unchanged
   }

The frame channel applies to the relay-mode ``UnreliableSequenced`` send from a client to its relay host. Frames the relay host forwards, and frames sent directly between peers, go out plain ``Unreliable`` and carry no ordering channel: the relay header's per-speaker sequence number orders them and drives packet-loss concealment, so several speakers never compete for one sequenced stream. The control channel carries the ``ReliableOrdered`` channel open, reply and close messages. See :ref:`ordering-channels`.

Receive Ordering and Loss
-------------------------

Voice frames travel unreliable, so they can arrive out of order or not at all. Each carries its sender's sequence number, and RakVoice decodes a speaker's frames strictly in that order.

- A frame behind a gap is held for up to ``RAKVOICE_REORDER_WAIT_MS`` (40ms) for the missing one, or until ``RAKVOICE_REORDER_MAX_HELD`` later frames are held. A late frame that arrives in that time is simply decoded in its place.
- A gap that stays open is filled, so the audio after it keeps its timing. The frame just before the held one is rebuilt from that frame's in-band FEC. Any before it are extrapolated by Opus packet-loss concealment if the last frame was decoded within ``RAKVOICE_CONCEAL_WINDOW_MS``, and are silence otherwise: by then the reader may already have played the gap as silence, and an extrapolation played after that would be the decaying echo of the word before it.
- At most ``RAKVOICE_MAX_CONCEALED_FRAMES`` are filled; the rest of a longer gap is skipped. A frame more than ``RAKVOICE_REORDER_WINDOW`` ahead restarts the stream from itself.
- ``Update()`` settles gaps whose wait has run out, so call it every tick.

A reader should keep its own playout buffer deeper than the reorder wait, and no deeper than about 200ms, which the concealment window is sized to.

Relay Hosts and Crowds
----------------------

A relay host's ``RelayFrame()`` queues each frame once for all its recipients: the payload is copied once and shared by every listener's send queue (``SendDatagramToMany``). Frames go out at ``Priority::Immediate``, so on a listener's busy connection they are placed near the front of the queue instead of behind its replication backlog.

A frame still queued after its lifetime is dropped unsent. That applies to the talker's send to the relay host and to the host's send to each listener:

.. code-block:: cpp

   rakVoice.SetFrameLifetime(120);  // Default: RAKVOICE_FRAME_LIFETIME_MS; 0 leaves only SetUnreliableTimeout()

A frame later than that arrives after the receiver has concealed its gap, so it would only add delay.

A frame too large for a path to carry whole is split for that listener only. That means a frame
over about 500 bytes, far past any voice bitrate, on a path whose MTU has stepped down to 576. A
split frame keeps its lifetime until its first part is sent, and from then on is delivered whole.

The relay host also caps what it forwards for each talker, in relay message bytes:

.. code-block:: cpp

   rakVoice.SetRelayRateLimit(20000, 10000);  // per second, burst; Default: twice a 64 kbps stream
   uint64_t dropped = rakVoice.GetRelayFramesOverBudget();

Choosing who hears whom is the host's job: pass ``RelayFrame()`` only the listeners that should hear the talker. With hundreds of players in one place, that means a cap on talkers per listener (the nearest few), not only a range.

Audio Backends
--------------

RakVoice doesn't include audio capture/playback. Use:

- **PortAudio** - Cross-platform (see ``Samples/RakVoice/``)
- **DirectSound** - Windows
- **FMOD** - Cross-platform
- **OpenAL** - Cross-platform

Dependencies
------------

RakVoice bundles the following libraries:

- **Opus 1.6.1** - Audio codec (BSD license)
- **RNNoise** - Noise suppression (BSD license)

These are fetched via CMake FetchContent and linked into the core MafiaNet
library automatically.

Sample Code
-----------

See ``Samples/RakVoice/`` for a complete example using PortAudio.

See Also
--------

* :doc:`overview` - Plugin basics
* :doc:`../getting-started/samples` - Sample applications
