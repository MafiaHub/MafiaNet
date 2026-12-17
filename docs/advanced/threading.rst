Threading
=========

What MafiaNet does on which thread, and what an application may call from where.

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
