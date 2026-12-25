/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

// CPU of a server's network thread (RakPeer::UpdateNetworkLoop) over real loopback sockets, with many
// connections each exchanging ~30 small reliable messages per second in both directions: the load of a 30 Hz
// game server. The server's threads are the ones its Startup() creates. Their CPU time comes from /proc (Linux)
// or Mach (macOS); elsewhere the CPU counters are not reported.

#include <benchmark/benchmark.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <thread>
#include <vector>
#include "mafianet/message_identifiers.h"
#include "mafianet/peer_handle.h"

#if defined(__linux__)
#include <dirent.h>
#include <fstream>
#include <string>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

using namespace MafiaNet;

namespace net_thread_bench_detail
{
using Clock = std::chrono::steady_clock;

// Thread id -> CPU nanoseconds, for every thread of this process.
std::map<uint64_t, uint64_t> ThreadCpuNs()
{
	std::map<uint64_t, uint64_t> threads;
#if defined(__linux__)
	if (DIR *dir = opendir("/proc/self/task"))
	{
		while (dirent *entry = readdir(dir))
		{
			if (entry->d_name[0] == '.')
			{
				continue;
			}
			// schedstat's first field is the time spent on a CPU, in nanoseconds.
			std::ifstream schedstat(std::string("/proc/self/task/") + entry->d_name + "/schedstat");
			uint64_t ns = 0;
			if (schedstat >> ns)
			{
				threads[std::stoull(entry->d_name)] = ns;
			}
		}
		closedir(dir);
	}
#elif defined(__APPLE__)
	thread_act_array_t list;
	mach_msg_type_number_t count = 0;
	if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS)
	{
		return threads;
	}
	for (mach_msg_type_number_t i = 0; i < count; ++i)
	{
		thread_identifier_info_data_t id;
		mach_msg_type_number_t idCount = THREAD_IDENTIFIER_INFO_COUNT;
		thread_basic_info_data_t basic;
		mach_msg_type_number_t basicCount = THREAD_BASIC_INFO_COUNT;
		if (thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t) &id, &idCount) == KERN_SUCCESS &&
		    thread_info(list[i], THREAD_BASIC_INFO, (thread_info_t) &basic, &basicCount) == KERN_SUCCESS)
		{
			const uint64_t us = (uint64_t) basic.user_time.seconds * 1'000'000 + (uint64_t) basic.user_time.microseconds +
			                    (uint64_t) basic.system_time.seconds * 1'000'000 + (uint64_t) basic.system_time.microseconds;
			threads[id.thread_id] = us * 1000;
		}
		mach_port_deallocate(mach_task_self(), list[i]);
	}
	vm_deallocate(mach_task_self(), (vm_address_t) list, count * sizeof(thread_act_t));
#endif
	return threads;
}

uint64_t CpuNsOf(const std::vector<uint64_t> &ids)
{
	const auto now = ThreadCpuNs();
	uint64_t total = 0;
	for (uint64_t id : ids)
	{
		const auto it = now.find(id);
		if (it != now.end())
		{
			total += it->second;
		}
	}
	return total;
}

void RakPeer_NetworkThreadCpu(benchmark::State &state)
{
	const int connections = static_cast<int>(state.range(0));
	const int hz = 30;
	std::array<char, 24> message{};
	message[0] = static_cast<char>(ID_USER_PACKET_ENUM);

	const auto before = ThreadCpuNs();
	Peer server;
	SocketDescriptor sd(0, "127.0.0.1");
	if (server->Startup(static_cast<unsigned>(connections), &sd, 1) != RAKNET_STARTED)
	{
		state.SkipWithError("server startup failed");
		return;
	}
	server->SetMaximumIncomingConnections(static_cast<unsigned short>(connections));
	std::vector<uint64_t> serverThreads;
	for (const auto &thread : ThreadCpuNs())
	{
		if (before.count(thread.first) == 0)
		{
			serverThreads.push_back(thread.first);
		}
	}

	const unsigned short port = server->GetInternalID().GetPort();
	const SystemAddress address("127.0.0.1", port);
	std::vector<std::unique_ptr<Peer>> clients;
	int incoming = 0;
	auto pumpServer = [&]
	{
		for (auto packet : server.incoming())
		{
			if (packet.id() == ID_SESSION_CONFIG_REQUEST)
			{
				server->AcceptSession(packet->guid, nullptr, 0);
			}
			incoming += packet.id() == ID_NEW_INCOMING_CONNECTION;
		}
	};
	auto drainClients = [&]
	{
		for (auto &client : clients)
		{
			for (auto packet : client->incoming())
			{
				(void) packet;
			}
		}
	};
	for (int i = 0; i < connections; ++i)
	{
		clients.push_back(std::make_unique<Peer>());
		Peer &client = *clients.back();
		if (client->Startup(1, &sd, 1) != RAKNET_STARTED || client->Connect("127.0.0.1", port, nullptr, 0) != CONNECTION_ATTEMPT_STARTED)
		{
			state.SkipWithError("client startup/connect failed");
			return;
		}
		pumpServer();
	}
	const auto deadline = Clock::now() + std::chrono::seconds(60);
	while (incoming < connections && Clock::now() < deadline)
	{
		pumpServer();
		drainClients();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	if (incoming < connections)
	{
		state.SkipWithError("handshakes timed out");
		return;
	}

	uint64_t received = 0;
	auto tick = [&]
	{
		server->Send(message.data(), message.size(), Priority::High, Reliability::ReliableOrdered, 0, UNASSIGNED_SYSTEM_ADDRESS, true);
		for (auto &client : clients)
		{
			(*client)->Send(message.data(), message.size(), Priority::High, Reliability::ReliableOrdered, 0, address, false);
		}
		drainClients();
		for (auto packet : server.incoming())
		{
			received += packet.id() == ID_USER_PACKET_ENUM;
		}
	};
	// One second into the steady state before measuring.
	const auto period = std::chrono::microseconds(1'000'000 / hz);
	auto next = Clock::now();
	for (int i = 0; i < hz; ++i)
	{
		tick();
		next += period;
		std::this_thread::sleep_until(next);
	}

	const int seconds = 5;
	double cpuSeconds = 0, wallSeconds = 0;
	received = 0;
	for (auto _ : state)
	{
		const uint64_t cpuStart = CpuNsOf(serverThreads);
		const auto start = Clock::now();
		next = start;
		for (int i = 0; i < hz * seconds; ++i)
		{
			tick();
			next += period;
			std::this_thread::sleep_until(next);
		}
		wallSeconds += std::chrono::duration<double>(Clock::now() - start).count();
		cpuSeconds += static_cast<double>(CpuNsOf(serverThreads) - cpuStart) / 1e9;
	}
	if (cpuSeconds > 0)
	{
		const double percent = 100.0 * cpuSeconds / wallSeconds;
		state.counters["server_net_cpu_pct"] = percent;
		state.counters["cpu_pct_per_1000_conn"] = percent * 1000.0 / connections;
	}
	state.counters["server_msgs_per_s"] = static_cast<double>(received) / wallSeconds;
}

BENCHMARK(RakPeer_NetworkThreadCpu)->ArgName("connections")->Arg(100)->Arg(400)->Unit(benchmark::kMillisecond)->UseRealTime()->Iterations(1);
} // namespace net_thread_bench_detail

using namespace net_thread_bench_detail;
