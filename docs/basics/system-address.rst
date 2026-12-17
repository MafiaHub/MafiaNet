SystemAddress
=============

``SystemAddress`` uniquely identifies a network endpoint by IP address and port.

Structure
---------

.. code-block:: cpp

   struct SystemAddress {
       // Either a sockaddr_in6 or a sockaddr_in, discriminated by sin_family
       union {
           sockaddr_in6 addr6;        // IPv6
           sockaddr_in addr4;         // IPv4
       } address;
       // ...
   };

Creating SystemAddress
----------------------

From String
~~~~~~~~~~~

.. code-block:: cpp

   MafiaNet::SystemAddress addr;
   addr.FromString("192.168.1.100:60000");

   // Or separately
   addr.FromString("192.168.1.100");
   addr.SetPortHostOrder(60000);

From IP and Port
~~~~~~~~~~~~~~~~

.. code-block:: cpp

   MafiaNet::SystemAddress addr("192.168.1.100", 60000);

   // Or using SetBinaryAddress
   MafiaNet::SystemAddress addr;
   addr.SetBinaryAddress("192.168.1.100");
   addr.SetPortHostOrder(60000);

Special Values
~~~~~~~~~~~~~~

.. code-block:: cpp

   // Unassigned (used for broadcast)
   MafiaNet::UNASSIGNED_SYSTEM_ADDRESS

   // Localhost
   MafiaNet::SystemAddress localhost("127.0.0.1", 60000);

Converting to String
--------------------

.. code-block:: cpp

   #include "mafianet/guid_util.h"

   MafiaNet::SystemAddress addr("192.168.1.100", 60000);

   // Full address with port
   const std::string str = MafiaNet::to_string(addr);   // "192.168.1.100|60000"

   // IP only
   const std::string ip = MafiaNet::to_string(addr, false);   // "192.168.1.100"

   // The member returns an owning string too (RakNetGUID and AddressOrGUID have the same)
   const std::string same = addr.ToString();            // "192.168.1.100|60000"
   const std::string colon = addr.ToString(true, ':');  // "192.168.1.100:60000"

   // With buffer (thread-safe)
   char buffer[MafiaNet::SystemAddress::TO_STRING_BUFFER_SIZE];
   addr.ToString(true, buffer, sizeof(buffer));

Getting Components
------------------

.. code-block:: cpp

   // Get port
   unsigned short port = addr.GetPort();

   // Get IP as string
   const std::string ip = MafiaNet::to_string(addr, false);

   // Check if valid
   if (addr != MafiaNet::UNASSIGNED_SYSTEM_ADDRESS) {
       // Address is valid
   }

Comparison
----------

.. code-block:: cpp

   MafiaNet::SystemAddress addr1("192.168.1.100", 60000);
   MafiaNet::SystemAddress addr2("192.168.1.100", 60000);

   if (addr1 == addr2) {
       // Same address
   }

   if (addr1 != MafiaNet::UNASSIGNED_SYSTEM_ADDRESS) {
       // Valid address
   }

SystemAddress vs RakNetGUID
---------------------------

MafiaNet provides two ways to identify peers:

**SystemAddress**:

- IP + Port combination
- Changes if client reconnects from different IP/port
- Used for network operations

**RakNetGUID**:

- Unique 64-bit identifier generated at startup
- Survives reconnections (if you track it)
- Better for player identification

.. code-block:: cpp

   // Get GUID from SystemAddress
   MafiaNet::RakNetGUID guid = peer->GetGuidFromSystemAddress(addr);

   // Get SystemAddress from GUID
   MafiaNet::SystemAddress addr = peer->GetSystemAddressFromGuid(guid);

PeerGuid: type-safe peer identity
---------------------------------

A ``RakNetGUID`` carries its value in a bare ``uint64_t`` (``RakNetGUID::g``), and
``NetworkID`` and a Flecs entity id are ``uint64_t`` values too. Because they all
collapse to the same primitive, the compiler lets you pass an object id where a
peer guid is expected, or vice-versa — a common source of silent bugs in
replication glue and ``void(uint64_t)`` callbacks.

``PeerGuid`` is a strong type that names a peer's guid value distinctly:

.. code-block:: cpp

   enum class PeerGuid : uint64_t {};

Because it is an ``enum class`` with a ``uint64_t`` underlying type, it is
trivially copyable and exactly 8 bytes, so it serializes **byte-identically** to
the raw ``uint64_t`` through ``BitStream`` (and therefore ``VariableDeltaSerializer``,
which writes through ``BitStream``) — it is fully wire-compatible and needs no
netcode change. What it adds is type safety: a ``PeerGuid`` will not implicitly
convert to or from ``NetworkID``.

.. code-block:: cpp

   // Convert between RakNetGUID and PeerGuid
   MafiaNet::PeerGuid    pg   = MafiaNet::ToPeerGuid(packet->guid);
   MafiaNet::RakNetGUID  guid = MafiaNet::ToGuid(pg);

   // Unassigned sentinel, mirroring UNASSIGNED_RAKNET_GUID
   if (pg != MafiaNet::UNASSIGNED_PEER_GUID) {
       // Valid peer guid
   }

Use ``PeerGuid`` in your own signatures and callbacks to stop peer ids and object
ids from being mixed up, while keeping the wire format unchanged.

Using with Send
---------------

You can use either SystemAddress or GUID with Send:

.. code-block:: cpp

   // Using SystemAddress
   peer->Send(&bs, MafiaNet::Priority::High, MafiaNet::Reliability::Reliable, 0, systemAddress, false);

   // Using GUID (AddressOrGUID accepts both)
   peer->Send(&bs, MafiaNet::Priority::High, MafiaNet::Reliability::Reliable, 0, guid, false);

Getting Your Own Address
------------------------

.. code-block:: cpp

   // Get your external address (as seen by a specific peer)
   MafiaNet::SystemAddress myAddr = peer->GetExternalID(remoteAddr);

   // Get your local/internal address
   MafiaNet::SystemAddress localAddr = peer->GetInternalID();

IPv6
----

For IPv6 addresses:

.. code-block:: cpp

   MafiaNet::SystemAddress addr6;
   addr6.FromString("2001:db8::1");
   addr6.SetPortHostOrder(60000);

   // Check if IPv6
   if (addr6.GetIPVersion() == 6) {
       // Handle IPv6
   }

IPv6 is always compiled in; there is no build switch. Sockets are dual-stack
by default (``SocketDescriptor::socketFamily == AF_UNSPEC``): one socket reaches
IPv4 and IPv6 peers, IPv4 peers are still reported as plain IPv4 addresses, and
``GetMyBoundAddress()`` on a wildcard socket reports ``127.0.0.1`` and its port
as an IPv4 socket does. Set ``socketFamily = AF_INET`` for an IPv4-only socket
(the pre-1.0.0 default), or ``requireDualStack = true`` to fail ``Startup()``
rather than fall back to IPv4. On Linux, a default socket on a port excludes a
separate ``AF_INET`` socket on the same port. An IPv4-mapped literal
(``::ffff:192.0.2.1``) is stored as the plain IPv4 address, so a peer reached
over a dual-stack socket compares equal to the same peer reached over IPv4.
``IsIPv4Mapped()`` and ``UnmapIPv4()`` expose that normalization for addresses
that come from elsewhere. See :doc:`../advanced/ipv6-support`.

See Also
--------

* :doc:`connecting` - Using addresses for connections
* :doc:`../guide/concepts` - Core networking concepts
