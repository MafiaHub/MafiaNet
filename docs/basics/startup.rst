Startup
=======

The first step to use MafiaNet is starting a peer. The modern API folds the
whole startup dance into a fluent builder — ``Peer::server()`` /
``Peer::client()`` (see :ref:`startup-builders` below); the classic API calls
``RakPeerInterface::Startup()`` directly.

.. _startup-builders:

Startup Builders (Peer::server / Peer::client)
----------------------------------------------

``MafiaNet::Peer::server()`` and ``MafiaNet::Peer::client()`` return fluent
builders that construct the ``SocketDescriptor``, call ``Startup()``, check the
result, and apply ``SetMaximumIncomingConnections()`` / ``Connect()`` in a
single chain. ``start()`` returns a ``MafiaNet::Result<Peer>``:

.. code-block:: cpp

   #include "mafianet/mafianet.h"

   auto server = MafiaNet::Peer::server()
       .port(60000)
       .max_connections(32)
       .start();                          // Startup + SetMaximumIncomingConnections
   if (!server) {
       printf("startup failed: %d\n", (int) server.error().startup);
       return -1;
   }

   auto client = MafiaNet::Peer::client()
       .max_connections(1)
       .connect("127.0.0.1", 60000)       // records the target
       .start();                          // Startup, then Connect

   MafiaNet::Peer peer = std::move(*client);   // Result<Peer> is move-only

On failure, ``result.error()`` preserves the underlying engine enum
(``StartupResult`` or ``ConnectionAttemptResult``) rather than collapsing it to
a bool. See :doc:`../api/core` for the full builder reference, including
passwords, bind addresses, and opt-in security.

The rest of this page documents the underlying ``Startup()`` call, which the
builders wrap and which remains fully supported.

Starting RakPeerInterface
-------------------------

.. code-block:: cpp

   StartupResult RakPeer::Startup(
       unsigned short maxConnections,
       SocketDescriptor *socketDescriptors,
       unsigned socketDescriptorCount,
       int threadPriority = -99999
   );

``Startup()`` will:

1. Generate ``RakNetGUID``, a unique identifier for this instance
2. Allocate the reliable connection slots (``maxConnections`` of them; :ref:`more can be added later <raising-the-limit>`)
3. Create one or more sockets (described by ``socketDescriptors``)

Before calling ``Startup()``, only raw UDP functions are available: ``Ping()``, ``AdvertiseSystem()``, and ``SendOutOfBand()``.

Parameters
----------

maxConnections
~~~~~~~~~~~~~~

MafiaNet preallocates memory for connections. Specify the maximum supported number of connections (both incoming and outgoing). If you want other systems to connect to you, also call ``SetMaximumIncomingConnections()`` with a value ≤ maxConnections. The most is 65,535; ``Startup()`` returns ``INVALID_MAX_CONNECTIONS`` above that.

.. _raising-the-limit:

The number can be raised while the peer runs, without disconnecting anybody:

.. code-block:: cpp

   // From 100 players and 32 waiting to 200 players and 32 waiting.
   if (server->RaiseMaximumNumberOfPeers(200 + 32))     // the new total, not the number to add
       server->SetMaximumIncomingConnections(200);      // after, so it never promises a slot that does not exist

``RaiseMaximumNumberOfPeers()`` allocates the added slots itself, on the calling thread, and returns ``false`` with
nothing changed when there is not enough memory. Connections keep their system index. Any thread may call it. The
number cannot be lowered: only ``Shutdown()`` frees slots, and the next ``Startup()`` sets its own number again. To
admit fewer players on a running server, lower ``SetMaximumIncomingConnections()``, which disconnects nobody.

The sockets need no change: every connection shares them, and their buffers do not depend on the number of connections.

socketDescriptors
~~~~~~~~~~~~~~~~~

In 95% of cases, use:

.. code-block:: cpp

   MafiaNet::SocketDescriptor sd(MY_LOCAL_PORT, 0);

For **servers/peers**: Set the port to your desired server port. This is the ``remotePort`` parameter clients will use with ``Connect()``.

For **clients**: Use port 0 to automatically pick a free port.

.. note::
   On Linux, ports ≤ 1000 require admin rights.

Multiple Socket Bindings
~~~~~~~~~~~~~~~~~~~~~~~~

For advanced users binding multiple network cards:

.. code-block:: cpp

   MafiaNet::SocketDescriptor sdArray[2];
   sdArray[0].port = SERVER_PORT_1;
   strcpy(sdArray[0].hostAddress, "192.168.0.1");
   sdArray[1].port = SERVER_PORT_2;
   strcpy(sdArray[1].hostAddress, "192.168.0.2");

   if (rakPeer->Startup(32, sdArray, 2) == MafiaNet::RAKNET_STARTED) {
       OnRakNetStarted();
   }

IPv6 Support
~~~~~~~~~~~~

IPv6 uses 16-byte addresses (e.g., ``fe80::7c:31f7:fec4:27de%14``) instead of 4-byte IPv4 addresses. NAT Punchthrough is not needed with IPv6.

To enable IPv6:

.. code-block:: cpp

   socketDescriptor.socketFamily = AF_INET6;

.. warning::
   IPv6 sockets can only connect to other IPv6 sockets. IPv4 sockets can only connect to IPv4.

threadPriority
~~~~~~~~~~~~~~

- **Windows**: Priority passed to ``_beginthreadex()``. Default (-99999) uses NORMAL_PRIORITY.
- **Linux**: Passed to ``pthread_attr_setschedparam()``. Default uses priority 1000.

Example: Basic Server Startup
-----------------------------

.. code-block:: cpp

   #include "mafianet/peer_interface.h"

   MafiaNet::RakPeerInterface* server = MafiaNet::RakPeerInterface::GetInstance();

   MafiaNet::SocketDescriptor sd(60000, 0);  // Port 60000

   MafiaNet::StartupResult result = server->Startup(100, &sd, 1);
   if (result != MafiaNet::RAKNET_STARTED) {
       printf("Failed to start: %d\n", result);
       return -1;
   }

   // Allow incoming connections
   server->SetMaximumIncomingConnections(100);

Example: Basic Client Startup
-----------------------------

.. code-block:: cpp

   MafiaNet::RakPeerInterface* client = MafiaNet::RakPeerInterface::GetInstance();

   MafiaNet::SocketDescriptor sd;  // Port 0 = auto-select
   client->Startup(1, &sd, 1);     // Only need 1 connection slot

Getting Your GUID
-----------------

After startup, get your unique identifier:

.. code-block:: cpp

   MafiaNet::RakNetGUID myGuid = peer->GetGuidFromSystemAddress(
       MafiaNet::UNASSIGNED_SYSTEM_ADDRESS
   );

See Also
--------

* :doc:`connecting` - How to connect to other systems
* :doc:`../getting-started/building` - Build configuration
