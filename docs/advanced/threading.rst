Threading
=========

What MafiaNet does on which thread, and what an application may call from where.

How often the network thread updates
------------------------------------

Every datagram received, and every ``Priority::Immediate`` send, wakes the peer's network thread, and each of its
updates goes over every connection. ``RakPeerInterface::SetMinimumUpdateInterval(microseconds)`` sets the shortest
time from the start of one update to the start of the next, so a busy server handles what arrives together instead of
going over all its connections for each datagram:

* It defaults to 1000 (1 ms), and to 0, no minimum, on Windows, where the default timer resolution can turn a wait of
  1 ms into one of 15 ms. The most is 10000.
* On a busy peer a received datagram or a ``Priority::Immediate`` send waits up to that much longer, plus what the
  system's timer overruns. After a quiet moment longer than the interval it is handled at once.
* Sends of other priorities do not wake the thread. They go with its next update, up to 10 ms later on an idle peer,
  whatever the interval.
* A peer updated through ``RunUpdateCycle()`` is not affected.

Thread pools: ThreadPoolExecutor
--------------------------------

``ecs::ServerConfig::executor`` takes any ``MafiaNet::ParallelExecutor`` (``mafianet/parallel_executor.h``) to
rebuild interest and serve clients on several threads. Implement it over the pool the application already has, or
use the one that ships with MafiaNet, ``MafiaNet::ThreadPoolExecutor`` (``mafianet/thread_pool_executor.h``):

.. code-block:: cpp

   MafiaNet::ThreadPoolExecutor pool;      // one worker per hardware thread, less the caller's
   MafiaNet::ecs::ServerConfig config;
   config.executor = &pool;                // not owned: keep the pool alive while the server runs

``ThreadPoolExecutor(n)`` starts ``n`` workers (``0`` runs every loop on the caller). The calling thread works
too, and every thread takes the next index until none is left. Any ``ParallelExecutor`` must:

* call ``fn(context, i)`` once for every ``i`` in ``[0, count)`` and return only when every call has returned and
  its effects are visible to the caller;
* if it throws, throw only after every call it started has returned.

``ThreadPoolExecutor`` also defines what happens when it is busy:

* **Nested:** a ``ParallelFor()`` called from inside one of its own iterations runs inline, on that iteration's
  thread.
* **Concurrent:** a ``ParallelFor()`` called while another thread's loop holds the workers does not wait; it runs
  inline on the calling thread.
* **Exceptions:** an iteration that throws does not stop the others. Once every iteration has returned, the first
  exception caught is rethrown. The pool stays usable.

Destroying the pool while a ``ParallelFor()`` runs, or from inside an iteration, is undefined.

A shared peer: one poller, one world
------------------------------------

With ``ecs::ServerConfig::sharedPeer`` or ``ecs::ClientConfig::sharedPeer``, another poller drains the peer
(``MafiaNet::Server``, ``MafiaNet::Client`` or the game's own ``Receive()`` loop), and the world takes its packets
from a plugin as that poller receives. The poller and the world may run on different threads:

* **Safe concurrently:** the poller calling ``Receive()`` / ``DeallocatePacket()`` (or ``Server::poll()``) while
  another thread runs ``world.progress()``. Replication's plugin hands packets over under its own lock, and
  replication sends through the peer's thread-safe ``Send``.
* **Not concurrent with the poller:** starting and stopping the role, that is setting ``ecs::Server`` /
  ``ecs::Client`` on the world (the first ``progress()`` after it attaches the plugin), removing it, and destroying
  the world (both detach it). ``AttachPlugin()`` and ``DetachPlugin()`` change the plugin list ``Receive()``
  walks without a lock. Start the role before the poller thread starts receiving and stop it after that thread
  stopped, or do both on the poller's thread.

Each world is used by one thread at a time, as Flecs requires.

The player roster
-----------------

``AcceptPlayer()``, ``GetPlayerId()``, ``GetPlayerGuid()`` and ``GetPlayerList()`` may be called from any thread,
concurrently with each other, with the peer's network thread and with the thread that calls ``Receive()``. The
roster is behind one lock; each call sees a consistent state, though a connection may close right after a call
returned.

Two Flecs worlds in one process
-------------------------------

A server world and a client world on two threads of one process (a listen server, or tests) share Flecs' process
state. The Flecs that MafiaNet fetches is built with ``FLECS_DISABLE_COUNTERS``: Flecs' allocation counters are plain
process-wide integers that both worlds increment, and nothing in MafiaNet reads them. A parent project that
provides its own Flecs should do the same (its statistics addon then reports no allocation counts).

Create and destroy the worlds on one thread: Flecs counts its OS API initializations in an unsynchronized integer.
``flecs::_::type_impl<T>::init`` rewrites a process-wide flag, always to the same value, each time a world registers
``T``; ThreadSanitizer reports it, and ``ci/tsan.supp`` suppresses it. Consumers running their own ThreadSanitizer
job can append that file to their suppressions.
