Congestion Control
==================

MafiaNet implements adaptive congestion control to maximize throughput while
avoiding network congestion. Understanding and tuning these settings is essential
for optimal game networking performance.

Overview
--------

The congestion control system:

* Monitors packet loss and round-trip times
* Adjusts send rate dynamically
* Prioritizes reliable over unreliable traffic
* Supports different algorithms for different use cases

Basic Configuration
-------------------

**Setting bandwidth limits:**

.. code-block:: cpp

   MafiaNet::RakPeerInterface* peer = MafiaNet::RakPeerInterface::GetInstance();

   // Pace new payload separately on each connection (bits per second).
   peer->SetPerConnectionOutgoingBandwidthLimit(400000);  // 50,000 bytes/s

   // Set unlimited (default)
   peer->SetPerConnectionOutgoingBandwidthLimit(0);

The sender spends its payload budget on each network update. A whole packet
can use part of the next update's budget. Retransmissions, ACKs, and protocol
headers add to the traffic observed at the socket.

**Checking connection quality:**

.. code-block:: cpp

   MafiaNet::RakNetStatistics stats;
   peer->GetStatistics(remoteAddress, &stats);

   printf("RTT: %d ms\n", peer->GetAveragePing(remoteAddress));
   printf("Packet loss: %.2f%%\n", stats.packetlossLastSecond * 100.0f);
   printf("Bandwidth: %d bytes/sec\n", stats.BPSLimitByCongestionControl);

Algorithm Selection
-------------------

Configure in ``RakNetDefinesOverrides.h``:

.. code-block:: cpp

   // Sliding window (TCP-like, recommended for most games)
   #define USE_SLIDING_WINDOW_CONGESTION_CONTROL 1

   // Fixed rate (no congestion control)
   #define USE_SLIDING_WINDOW_CONGESTION_CONTROL 0

Priority and Reliability
------------------------

**Message priorities:**

.. code-block:: cpp

   // Immediate send (highest priority)
   peer->Send(&bs, MafiaNet::Priority::Immediate, MafiaNet::Reliability::ReliableOrdered, 0, addr, false);

   // High priority (game state)
   peer->Send(&bs, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, 0, addr, false);

   // Medium priority (player updates)
   peer->Send(&bs, MafiaNet::Priority::Medium, MafiaNet::Reliability::UnreliableSequenced, 0, addr, false);

   // Low priority (chat, non-critical)
   peer->Send(&bs, MafiaNet::Priority::Low, MafiaNet::Reliability::Reliable, 0, addr, false);

**Reliability types:**

* ``MafiaNet::Reliability::Reliable`` - Guaranteed delivery, any order
* ``MafiaNet::Reliability::ReliableOrdered`` - Guaranteed delivery, in order
* ``MafiaNet::Reliability::ReliableSequenced`` - Guaranteed, newest only
* ``MafiaNet::Reliability::Unreliable`` - No guarantee, lowest overhead
* ``MafiaNet::Reliability::UnreliableSequenced`` - No guarantee, newest only

Priorities are weighted, not strict. Within one priority messages leave in the order they were
queued, so a message joins the back of everything already waiting at its priority. A message of
another priority is placed just behind the message at the front of the queue, how far behind set by
its priority, and is not held back by the backlog of the other priorities.

Messages that go stale
----------------------

When a connection is congested, what is sent to it waits in its send queue. Some data is worthless
once late, such as a voice frame or the newest position. Give such a message a lifetime: if it is
still queued when its lifetime runs out, it is dropped unsent, without using any bandwidth, and
counted in ``RakNetStatistics::expiredUnreliableMessages``.

.. code-block:: cpp

   MafiaNet::DatagramSendOptions options;
   options.priority = MafiaNet::Priority::Immediate;
   options.lifetimeMs = 100; // counted from this call
   peer->SendDatagram(frame, frameLength, options, guid);

A lifetime applies only to unreliable messages, which is what ``SendDatagram`` sends. Such a message
is sent whole, and one the path cannot carry whole is refused as ``TooLarge`` unless
``DatagramSendOptions::splitIfTooLarge`` is set. With it, the message is split and its parts are sent
reliably, so it arrives whole or not at all. It keeps its lifetime until its first part is sent; once
part of it may be at the receiver, the rest is sent however long that takes.
``SetUnreliableTimeout()`` (1000 ms by default) is a looser limit for every unreliable message on
every connection. A lifetime is checked when the message would be sent. The timeout is not: it is
enforced by a cull that runs every half timeout, so a message can still be sent up to half a
timeout after its timeout has run out. Drops from either are counted in that statistic. With ``Reliability::UnreliableWithAckReceipt`` a dropped message
is reported as ``ID_SND_RECEIPT_LOSS``.

One message, many connections
-----------------------------

``SendDatagramToMany`` queues one unreliable message for a list of connections. The payload is
copied once and all the connections share that copy, so each target costs a queue entry rather than
an allocation and a copy. Use it when a server relays one message to many players, as a voice relay
does. Targets are named by GUID, and are found by binary search whether or not the GUID still
carries the index hint it arrived with. Targets that are not connected, or whose path cannot carry
the message unfragmented, are skipped, and the result says how many were queued. Each connection
applies the lifetime separately, so a congested listener drops its copy without delaying the
others.

Tuning Parameters
-----------------

.. code-block:: cpp

   // MTU is negotiated per connection during the handshake -- the connecting peer
   // probes 1400, 1280, 1024 then 576 and keeps the largest size the path passed.
   // There is no setter; read the result back with:
   peer->GetMTUSize(remoteAddress);

   // The ceiling is compile-time. Lower MAXIMUM_MTU_SIZE (mafianet/mtu_size.h) if
   // your peers sit behind tunnelling with more overhead than 1400 leaves room for.

   // Timeout settings
   peer->SetTimeoutTime(10000, remoteAddress);  // 10 seconds

   // Packet ordering channels (0-31)
   // Use different channels for independent data streams
   peer->Send(&bs, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, 0, addr, false);  // Channel 0
   peer->Send(&bs2, MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered, 1, addr, false); // Channel 1

MTU Black Holes
---------------

The handshake probes the path MTU in one direction only. A tunnel that drops, rather than
fragments, datagrams over its ceiling on the other direction (OpenVPN and friends) lets the
connection establish and then black-holes its large datagrams. The reliability layer detects this
and steps the connection's MTU down one rung of the same ladder (1400, 1280, 1024, 576),
re-splitting every queued message that no longer fits. ``GetMTUSize()`` reports the new size and
``RakNetStatistics::mtuStepDowns`` counts the steps. A step is permanent for the connection.

It steps down only on a size-specific signature: a packet that would shrink at the next rung has
gone unacknowledged through 4 transmissions, and 12 resend rounds in a row have each seen such a
large packet fail, without a datagram of their size being acknowledged in between. Ordinary loss
hits datagrams of every size, so on a lossy link some large datagrams still get through and the
count starts over; a black hole drops them all. Failures detected together, such as the many
fragments of a bulk transfer whose timeouts expire at once, count as one round. Detection
therefore takes about 12 retransmission timeouts.

Messages re-split after a step-down are still delivered exactly once, and leave no gap in the
receiver's reliable-message window. The original's unacknowledged packets are dropped with their
reliable message numbers, and the receiver may have none, some or all of them: a step-down can be
a false positive, where the original arrived and only its acks were lost. So the re-split copy
starts with a header naming those numbers. The receiver marks them received, and delivers the copy
only if one of them had not arrived, which means the original can no longer complete. If all of
them had arrived, the original was delivered and the copy is dropped.

Statistics Monitoring
---------------------

.. code-block:: cpp

   MafiaNet::RakNetStatistics stats;
   peer->GetStatistics(addr, &stats);

   // Key metrics
   stats.messageInSendBuffer;        // Pending messages
   stats.bytesInSendBuffer;          // Pending bytes
   stats.packetlossLastSecond;       // Recent packet loss
   stats.BPSLimitByCongestionControl; // Current bandwidth limit
   stats.mtuStepDowns;               // MTU black-hole step-downs

See Also
--------

* :doc:`debugging-disconnects` - Timeout issues
* :doc:`preprocessor-directives` - Build options
* :doc:`../basics/bitstreams` - Efficient serialization

Sending an unreliable message in one datagram
--------------------------------------------

Use ``GetMaxUnfragmentedPayload(target, reliability)`` to size a message for
a connected peer. The result is in application bytes, including your message
ID. It accounts for the negotiated transport MTU, cipher overhead and the
header for the requested delivery mode. An unknown target or invalid mode
returns zero. The value can change during a connection.

.. code-block:: cpp

   auto result = peer->SendDatagram(snapshot, MafiaNet::Priority::High,
                                    MafiaNet::Reliability::UnreliableSequenced, 0, target);
   if (result.status == MafiaNet::DatagramSendStatus::TooLarge) {
       // Rebuild the next snapshot with fewer records.
   }

``SendDatagram`` accepts a ``BitStream`` or a byte buffer for one remote peer.
It checks the current ceiling at submission and the transport checks again
on the network thread. ``TooLarge`` queues zero bytes. ``Queued`` means the
message was accepted for unreliable delivery. If the path shrinks before
transmission, the transport can discard the queued message. Use
``UnreliableWithAckReceipt`` and the returned receipt number to observe a
size-related discard or an expired queue entry as ``ID_SND_RECEIPT_LOSS``
on an active connection.
The other supported modes are ``Unreliable`` and ``UnreliableSequenced``.

Ordinary ``Send`` supports larger messages through fragmentation. Oversized
unreliable messages on that path use reliable fragments for reassembly.
The single-datagram guarantee concerns MafiaNet fragmentation. Encapsulation
and IP fragmentation elsewhere on the network depend on the actual path.
