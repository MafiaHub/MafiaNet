/*
 *  Copyright (c) 2026, MafiaHub
 *
 *  This source code is licensed under the MIT-style license found in the
 *  license.txt file in the root directory of this source tree.
 */

#include "SimulatedNetwork.h"
#include "mafianet/server.h"
#include "mafianet/client.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <new>

#ifdef _WIN32
#include <ws2tcpip.h> // inet_pton
#else
#include <arpa/inet.h> // inet_pton
#endif

#include "mafianet/assert.h"
#include "mafianet/message_identifiers.h"

namespace MafiaNet
{
namespace simulated_network_detail
{
// Starts away from zero: a time of 0 means "never" in several places.
const TimeUS kEpochUS = 1'000'000;
// Atomic: a plugin may run a helper thread of its own (UDPProxyServer's UDPForwarder) that reads
// the clock while Step() advances it.
std::atomic<TimeUS> g_virtualNowUS{kEpochUS};
bool g_networkAlive = false;
} // namespace simulated_network_detail

using namespace simulated_network_detail;

// A bound endpoint on the simulated network. Send() hands the datagram to
// the network; delivery happens in SimulatedNetwork::Step.
class SimulatedNetwork::SimSocket : public RakNetSocket2
{
public:
	// \a ipv4Alias, when assigned, makes this a dual-stack socket bound to
	// both \a address (IPv6) and \a ipv4Alias.
	SimSocket(SimulatedNetwork *network, const SystemAddress &address, const SystemAddress &ipv4Alias)
	    : network(network), ipv4Alias(ipv4Alias)
	{
		SetSocketType(RNS2T_USER);
		boundAddress = address;
		dualStack = ipv4Alias != UNASSIGNED_SYSTEM_ADDRESS;
	}

	RNS2SendResult Send(RNS2_SendParameters *sendParameters) override
	{
		const SystemAddress &from =
		    dualStack && sendParameters->systemAddress.GetIPVersion() == 4 ? ipv4Alias : boundAddress;
		network->Enqueue(from, sendParameters->systemAddress, sendParameters->data, sendParameters->length);
		return sendParameters->length;
	}

	int Resolve(const char *host, unsigned short port, SystemAddress *out, int maxOut) const override
	{
		return network->Resolve(host, port, out, maxOut);
	}

private:
	SimulatedNetwork *network;
	SystemAddress ipv4Alias;
};

SimulatedNetwork::SimulatedNetwork(uint32_t seed)
    : lcgState(seed ? seed : 1)
{
	RakAssert(!g_networkAlive && "only one SimulatedNetwork at a time");
	g_networkAlive = true;
	g_virtualNowUS = kEpochUS;
	SetTimeSourceOverride(&SimulatedNetwork::VirtualClock);
}

SimulatedNetwork::~SimulatedNetwork()
{
	for (RakPeer *peer : peers)
	{
		peer->Shutdown(0);
		if (servers.erase(peer) || clients.erase(peer))
		{
			continue;
		}
		if (peersInStorage.count(peer) != 0)
		{
			peer->~RakPeer();
		}
		else
		{
			RakPeerInterface::DestroyInstance(peer);
		}
	}
	SetTimeSourceOverride(nullptr);
	g_networkAlive = false;
}

TimeUS SimulatedNetwork::VirtualClock()
{
	return g_virtualNowUS;
}

TimeUS SimulatedNetwork::Now() const
{
	return g_virtualNowUS;
}

RakPeer *SimulatedNetwork::AddPeer(unsigned int maxConnections, unsigned short maxIncoming, unsigned short port)
{
	return StartPeer(static_cast<RakPeer *>(RakPeerInterface::GetInstance()), maxConnections, maxIncoming, port);
}

Server &SimulatedNetwork::AddServer(ServerCapacity capacity)
{
	Peer owner;
	auto *peer = static_cast<RakPeer *>(owner.get());
	StartPeer(peer, capacity.connected + capacity.pending, static_cast<unsigned short>(capacity.connected), 0);
	peer->SetMaximumIncomingConnections(static_cast<unsigned short>(capacity.connected), static_cast<unsigned short>(capacity.reserved));
	peer->SetMaximumPendingSessions(static_cast<unsigned short>(capacity.pending), static_cast<unsigned short>(capacity.pending_per_address));
	SetReceiveEnabled(peer, false);
	auto inserted = servers.emplace(peer, std::make_unique<Server>(std::move(owner)));
	return *inserted.first->second;
}

Client &SimulatedNetwork::AddClient(const RakPeer *server, std::string_view session, PublicKey *pin)
{
	Peer owner;
	auto *peer = static_cast<RakPeer *>(owner.get());
	peer->SetSessionConfig(session.data(), static_cast<unsigned int>(session.size()));
	StartPeer(peer, 1, 0, 0);
	SetReceiveEnabled(peer, false);
	const SystemAddress target = AddressOf(server);
	char host[64];
	target.ToString(false, host, sizeof(host));
	const ConnectionAttemptResult started = peer->Connect(host, target.GetPort(), nullptr, 0, pin);
	RakAssert(started == CONNECTION_ATTEMPT_STARTED);
	(void) started;
	auto inserted = clients.emplace(peer, std::make_unique<Client>(std::move(owner)));
	return *inserted.first->second;
}

RakPeer *SimulatedNetwork::AddPeerV6(unsigned int maxConnections, unsigned short maxIncoming, unsigned short port)
{
	return StartPeer(static_cast<RakPeer *>(RakPeerInterface::GetInstance()), maxConnections, maxIncoming, port, Family::V6);
}

RakPeer *SimulatedNetwork::AddPeerDualStack(unsigned int maxConnections, unsigned short maxIncoming, unsigned short port)
{
	return StartPeer(static_cast<RakPeer *>(RakPeerInterface::GetInstance()), maxConnections, maxIncoming, port,
	                 Family::DualStack);
}

void SimulatedNetwork::AddHostName(const char *name, std::vector<SystemAddress> addresses)
{
	hostNames[name] = std::move(addresses);
}

int SimulatedNetwork::Resolve(const char *host, unsigned short port, SystemAddress *out, int maxOut) const
{
	if (host == nullptr || out == nullptr || maxOut <= 0)
	{
		return 0;
	}
	unsigned char literal[16];
	if (inet_pton(AF_INET, host, literal) == 1 || inet_pton(AF_INET6, host, literal) == 1)
	{
		// Numeric, so FromString never reaches a real resolver.
		return out[0].FromStringExplicitPort(host, port) ? 1 : 0;
	}
	auto it = hostNames.find(host);
	if (it == hostNames.end())
	{
		return 0;
	}
	int count = 0;
	for (const SystemAddress &address : it->second)
	{
		if (count == maxOut)
		{
			break;
		}
		out[count] = address;
		out[count].SetPortHostOrder(port);
		++count;
	}
	return count;
}

RakPeer *SimulatedNetwork::AddPeerInStorage(void *storage, unsigned int maxConnections, unsigned short maxIncoming,
                                            unsigned short port)
{
	RakPeer *peer = new (storage) RakPeer();
	peersInStorage.insert(peer);
	return StartPeer(peer, maxConnections, maxIncoming, port);
}

RakPeer *SimulatedNetwork::StartPeer(RakPeer *peer, unsigned int maxConnections, unsigned short maxIncoming,
                                     unsigned short port, Family family, unsigned hostNumber)
{
	peer->SetSocketFactory(this);
	peer->SetManualUpdate(true);
	const bool modeSet = peer->SetEncryptionMode(newPeerEncryptionMode);
	if (hasNewPeerReceiveBacklogLimit)
	{
		peer->SetReceiveBacklogLimit(newPeerReceiveBacklogLimit);
	}
	RakAssert(modeSet);
	(void) modeSet;
	if (hasNewPeerIdentityKey)
	{
		const bool keySet = peer->SetIdentityKey(newPeerIdentityKey);
		RakAssert(keySet);
		(void) keySet;
	}

	if (hostNumber == 0)
	{
		hostNumber = nextHost++;
	}
	char host[32];
	// 10.0.0.<n> for the first 255 hosts; larger networks carry into the third octet.
	if (family == Family::V4)
	{
		std::snprintf(host, sizeof(host), "10.0.%u.%u", hostNumber / 256, hostNumber % 256);
	}
	else
	{
		std::snprintf(host, sizeof(host), "2001:db8::%x", hostNumber);
	}
	// Skip the OS address enumeration: the peer reports this address as
	// its own, so handshakes carry the same bytes on every machine.
	peer->SetInternalID(SystemAddress(host, port ? port : 60000), 0);
	if (family == Family::DualStack)
	{
		char host4[32];
		std::snprintf(host4, sizeof(host4), "10.0.%u.%u", hostNumber / 256, hostNumber % 256);
		pendingIpv4Alias = SystemAddress(host4, port ? port : 60000);
		peer->SetInternalID(pendingIpv4Alias, 1);
		ipv4Aliases[peer] = pendingIpv4Alias;
	}

	SocketDescriptor descriptor(port ? port : 60000, host);
	const StartupResult result = peer->Startup(maxConnections, &descriptor, 1);
	pendingIpv4Alias = UNASSIGNED_SYSTEM_ADDRESS;
	RakAssert(result == RAKNET_STARTED);
	(void) result;
	peer->SetMaximumIncomingConnections(maxIncoming);

	peers.push_back(peer);
	inboxes[peer];
	return peer;
}

RakPeer *SimulatedNetwork::RestartPeer(RakPeer *peer, unsigned int maxConnections, unsigned short maxIncoming)
{
	// Only plain IPv4 peers made by AddPeer: the restarted one is rebuilt the same way.
	if (servers.count(peer) || peersInStorage.count(peer) || ipv4Aliases.count(peer))
	{
		return nullptr;
	}
	const SystemAddress address = AddressOf(peer);
	if (address.GetIPVersion() != 4)
	{
		return nullptr;
	}
	const unsigned hostNumber = (unsigned) (ntohl(address.address.addr4.sin_addr.s_addr) & 0xFF);

	// Shutdown(0) sends nothing: no disconnection notification, exactly as a crash.
	peer->Shutdown(0);
	RakPeerInterface::DestroyInstance(peer);
	peers.erase(std::find(peers.begin(), peers.end(), peer));
	inboxes.erase(peer);
	receiveDisabled.erase(peer);

	return StartPeer(static_cast<RakPeer *>(RakPeerInterface::GetInstance()), maxConnections, maxIncoming,
	                 address.GetPort(), Family::V4, hostNumber);
}

bool SimulatedNetwork::StepDownMtu(RakPeer *sender, const SystemAddress &destination)
{
	auto *remote = sender->GetRemoteSystemFromSystemAddress(destination, true, true);
	if (!remote)
	{
		return false;
	}
	const int old = remote->reliabilityLayer.GetCurrentMtuBytes();
	remote->reliabilityLayer.StepDownMtuAfterBlackHole();
	return remote->reliabilityLayer.GetCurrentMtuBytes() < old;
}

bool SimulatedNetwork::ReadSendBudget(const RakPeer *sender, const SystemAddress &destination, SendBudget &budget, const std::function<void(const InternalPacket &)> &visitQueued) const
{
	const auto *remote = sender->GetRemoteSystemFromSystemAddress(destination, true, true);
	if (!remote)
	{
		return false;
	}
	const auto &layer = remote->reliabilityLayer;
	budget.windowBytes = layer.congestionManager.GetCWNDLimit();
	budget.nakRetryBytes = layer.nakRetryBytes;
	budget.rtoRetryBytes = layer.rtoRetryBytes;
	budget.nakRetryWindowCuts = layer.nakRetryWindowCuts;
	budget.rtoRetryWindowCuts = layer.rtoRetryWindowCuts;
	budget.inFlightBytes = layer.unacknowledgedBytes;
	budget.queued = false;
	for (const auto &entry : layer.outgoingPacketBuffer)
	{
		if (!entry.packet->data)
		{
			continue; // expired unreliable payload awaiting removal from the heap
		}
		budget.queued = true;
		if (!visitQueued)
		{
			break;
		}
		visitQueued(*entry.packet);
	}
	budget.capBlocked = layer.statistics.isLimitedByOutgoingBandwidthLimit;
	return true;
}

SystemAddress SimulatedNetwork::AddressOf(const RakPeer *peer) const
{
	return const_cast<RakPeer *>(peer)->GetInternalID(UNASSIGNED_SYSTEM_ADDRESS, 0);
}

SystemAddress SimulatedNetwork::AddressOf(const RakPeer *peer, int ipVersion) const
{
	auto alias = ipv4Aliases.find(peer);
	if (ipVersion == 4 && alias != ipv4Aliases.end())
	{
		return alias->second;
	}
	const SystemAddress primary = AddressOf(peer);
	return primary.GetIPVersion() == ipVersion ? primary : UNASSIGNED_SYSTEM_ADDRESS;
}

RakNetSocket2 *SimulatedNetwork::Create(const SocketDescriptor &descriptor, unsigned int)
{
	SystemAddress address(descriptor.hostAddress, descriptor.port);
	if (sockets.count(address) || (pendingIpv4Alias != UNASSIGNED_SYSTEM_ADDRESS && sockets.count(pendingIpv4Alias)))
	{
		return nullptr; // port in use
	}
	SimSocket *socket = new SimSocket(this, address, pendingIpv4Alias);
	sockets[address] = socket;
	if (pendingIpv4Alias != UNASSIGNED_SYSTEM_ADDRESS)
	{
		sockets[pendingIpv4Alias] = socket;
	}
	return socket;
}

void SimulatedNetwork::Destroy(RakNetSocket2 *socket)
{
	for (auto it = sockets.begin(); it != sockets.end();)
	{
		if (it->second == socket)
		{
			it = sockets.erase(it);
		}
		else
		{
			++it;
		}
	}
	delete static_cast<SimSocket *>(socket);
}

void SimulatedNetwork::SetLink(const RakPeer *from, const RakPeer *to, const LinkRule &rule)
{
	links[std::make_pair(AddressOf(from), AddressOf(to))] = rule;
}

void SimulatedNetwork::SetLinkBothWays(const RakPeer *a, const RakPeer *b, const LinkRule &rule)
{
	SetLink(a, b, rule);
	SetLink(b, a, rule);
}

void SimulatedNetwork::SetLink(const SystemAddress &from, const SystemAddress &to, const LinkRule &rule)
{
	links[std::make_pair(from, to)] = rule;
}

void SimulatedNetwork::SetLinkBothWays(const SystemAddress &a, const SystemAddress &b, const LinkRule &rule)
{
	SetLink(a, b, rule);
	SetLink(b, a, rule);
}

const SimulatedNetwork::LinkRule &SimulatedNetwork::RuleFor(const SystemAddress &from, const SystemAddress &to) const
{
	auto it = links.find(std::make_pair(from, to));
	return it == links.end() ? defaultRule : it->second;
}

uint32_t SimulatedNetwork::NextRandom()
{
	lcgState = lcgState * 1'664'525u + 1'013'904'223u;
	return lcgState >> 8;
}

void SimulatedNetwork::InjectDatagram(const SystemAddress &from, const RakPeer *to, const unsigned char *data, int length)
{
	InFlight datagram;
	datagram.deliverAt = g_virtualNowUS;
	datagram.sequence = nextSequence++;
	datagram.from = from;
	datagram.to = AddressOf(to);
	datagram.bytes.assign(data, data + length);
	inFlight.push_back(std::move(datagram));
}

void SimulatedNetwork::Enqueue(const SystemAddress &from, const SystemAddress &to, const char *data, int length)
{
	++datagramsSent;
	if (tap)
	{
		tap(from, to, data, length);
	}
	const LinkRule &rule = RuleFor(from, to);
	TimeUS departure = g_virtualNowUS;
	// Charge IP and UDP headers as well as the encrypted datagram payload.
	const auto wireBytes = static_cast<unsigned>(length) + (to.GetIPVersion() == 6 ? 48u : 28u);
	if (rule.dark || length > rule.maxDatagramBytes ||
	    (rule.bottleneck && !rule.bottleneck->Admit(g_virtualNowUS, wireBytes, departure)))
	{
		++datagramsDropped;
		return;
	}
	if (rule.lossPercent > 0 && (int) (NextRandom() % 100u) < rule.lossPercent)
	{
		if (rule.bottleneck)
		{
			++rule.bottleneck->randomDrops;
		}
		++datagramsDropped;
		return;
	}
	uint32_t delayMs = rule.delayMs;
	if (rule.reorderPerThousand && (NextRandom() >> 12) % 1000 < rule.reorderPerThousand)
	{
		delayMs += rule.reorderDelayMs;
	}
	if (rule.jitterMs)
	{
		delayMs += NextRandom() % (rule.jitterMs + 1);
	}

	InFlight datagram;
	datagram.deliverAt = departure + (TimeUS) delayMs * 1000;
	datagram.sequence = nextSequence++;
	datagram.from = from;
	datagram.to = to;
	datagram.bytes.assign(data, data + length);
	inFlight.push_back(std::move(datagram));
}

void SimulatedNetwork::DeliverDue()
{
	// Deliveries can enqueue replies; take the due set first.
	std::vector<InFlight> due;
	auto split = std::stable_partition(inFlight.begin(), inFlight.end(),
	                                   [](const InFlight &d)
	                                   { return d.deliverAt > g_virtualNowUS; });
	std::move(split, inFlight.end(), std::back_inserter(due));
	inFlight.erase(split, inFlight.end());
	std::sort(due.begin(), due.end(), [](const InFlight &a, const InFlight &b)
	          { return a.deliverAt != b.deliverAt ? a.deliverAt < b.deliverAt : a.sequence < b.sequence; });

	for (InFlight &datagram : due)
	{
		auto it = sockets.find(datagram.to);
		if (it == sockets.end())
		{
			++datagramsDropped;
			continue;
		}
		SimSocket *socket = it->second;
		RNS2EventHandler *handler = socket->GetEventHandler();
		if (!handler)
		{
			continue;
		}
		if (datagram.bytes.empty() || datagram.bytes.size() > MAXIMUM_MTU_SIZE)
		{
			continue;
		}
		RNS2RecvStruct *recv = handler->AllocRNS2RecvStruct();
		std::memcpy(recv->data, datagram.bytes.data(), datagram.bytes.size());
		recv->bytesRead = (int) datagram.bytes.size();
		recv->systemAddress = datagram.from;
		recv->timeRead = g_virtualNowUS;
		recv->socket = socket;
		handler->OnRNS2Recv(recv);
	}
}

void SimulatedNetwork::Step(uint32_t ms)
{
	for (uint32_t tick = 0; tick < ms; ++tick)
	{
		g_virtualNowUS += 1000;
		DeliverDue();
		for (RakPeer *peer : peers)
		{
			peer->RunManualUpdate();
			if (receiveDisabled.count(peer) != 0)
			{
				continue;
			}
			for (Packet *packet = peer->Receive(); packet; packet = peer->Receive())
			{
				if (packet->data[0] == ID_SESSION_CONFIG_REQUEST && onSessionRequest)
				{
					onSessionRequest(*peer, *packet);
				}
				Message message;
				message.id = packet->length ? packet->data[0] : 0;
				message.data.assign(packet->data, packet->data + packet->length);
				message.systemAddress = packet->systemAddress;
				message.guid = packet->guid;
				message.playerId = packet->playerId;
				message.disconnectCause = packet->disconnectCause;
				inboxes[peer].push_back(std::move(message));
				peer->DeallocatePacket(packet);
			}
		}
	}
}

void SimulatedNetwork::SetReceiveEnabled(const RakPeer *peer, bool enabled)
{
	if (enabled)
	{
		receiveDisabled.erase(peer);
	}
	else
	{
		receiveDisabled.insert(peer);
	}
}

bool SimulatedNetwork::RunUntil(const std::function<bool()> &pred, uint32_t maxSimMs, uint32_t stepMs)
{
	for (uint32_t elapsed = 0; elapsed < maxSimMs; elapsed += stepMs)
	{
		if (pred())
		{
			return true;
		}
		Step(stepMs);
	}
	return pred();
}

std::vector<SimulatedNetwork::Message> &SimulatedNetwork::Inbox(const RakPeer *peer)
{
	return inboxes[peer];
}

const SimulatedNetwork::Message *SimulatedNetwork::Find(const RakPeer *peer, MessageID id) const
{
	auto it = inboxes.find(peer);
	if (it == inboxes.end())
	{
		return nullptr;
	}
	for (const Message &message : it->second)
	{
		if (message.id == id)
		{
			return &message;
		}
	}
	return nullptr;
}

bool SimulatedNetwork::RunUntilReceived(const RakPeer *peer, MessageID id, uint32_t maxSimMs)
{
	return RunUntil([&]
	                { return Received(peer, id); }, maxSimMs);
}

ConnectionAttemptResult SimulatedNetwork::StartConnect(RakPeer *from, const RakPeer *to)
{
	const SystemAddress target = AddressOf(to);
	char host[64];
	target.ToString(false, host, sizeof(host));
	return from->Connect(host, target.GetPort(), nullptr, 0);
}

bool SimulatedNetwork::Connect(RakPeer *client, RakPeer *server, uint32_t maxSimMs)
{
	if (StartConnect(client, server) != CONNECTION_ATTEMPT_STARTED)
	{
		return false;
	}
	return RunUntil([&]
	                { return Received(client, ID_CONNECTION_REQUEST_ACCEPTED) && Received(server, ID_NEW_INCOMING_CONNECTION); }, maxSimMs);
}
} // namespace MafiaNet
