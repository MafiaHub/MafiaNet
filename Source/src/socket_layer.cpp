/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2016-2020, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

/// \file
/// \brief SocketLayer class implementation
///

#include "mafianet/socket_layer.h"
#include "mafianet/assert.h"
#include "mafianet/types.h"
#include "mafianet/peer.h"
#include "mafianet/get_time.h"
#include "mafianet/linux_strings.h"
#include "mafianet/socket_defines.h"
#include "mafianet/linux_adapter.h"
#include "mafianet/osx_adapter.h"
#ifndef _WIN32
#include <netdb.h>
#endif

#ifdef _WIN32
#include <tchar.h>
#else
#ifndef _T
#define _T(x) (x)
#endif
#endif

using namespace MafiaNet;

#if USE_SLIDING_WINDOW_CONGESTION_CONTROL != 1
#include "mafianet/cc_udt.h"
#else
#include "mafianet/cc_sliding_window.h"
#endif

//SocketLayerOverride *SocketLayer::slo=0;

#ifdef _WIN32

#include "mafianet/wsa_startup_singleton.h"
#include "mafianet/windows_includes.h"

#else

#include <string.h> // memcpy
#include <unistd.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <errno.h> // error numbers
#include <stdio.h> // RAKNET_DEBUG_PRINTF
#include <netinet/in.h>
#include <net/if.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>

#endif

#include "mafianet/sleep.h"
#include <stdio.h>
#include "mafianet/itoa.h"
#include <vector>

namespace MafiaNet
{
extern void ProcessNetworkPacket(const SystemAddress systemAddress, const char *data, const int length, RakPeer *rakPeer, MafiaNet::TimeUS timeRead);
//extern void ProcessNetworkPacket( const SystemAddress systemAddress, const char *data, const int length, RakPeer *rakPeer, RakNetSocket* rakNetSocket, MafiaNet::TimeUS timeRead );
} // namespace MafiaNet

// http://beej.us/guide/bgnet/output/html/singlepage/bgnet.html#ip4to6
// http://beej.us/guide/bgnet/output/html/singlepage/bgnet.html#getaddrinfo

void PrepareAddrInfoHints(addrinfo *hints)
{
	memset(hints, 0, sizeof(addrinfo)); // make sure the struct is empty; ai_family AF_UNSPEC
	hints->ai_socktype = SOCK_DGRAM; // UDP sockets
	hints->ai_flags = AI_PASSIVE; // fill in my IP for me
}

// fe80::/10, checked on the bytes rather than with IN6_IS_ADDR_LINKLOCAL, whose
// availability and constness differ across Winsock and POSIX systems.
static bool IsLinkLocalIPv6(const SystemAddress &systemAddress)
{
	const unsigned char *b = reinterpret_cast<const unsigned char *>(&systemAddress.address.addr6.sin6_addr);
	return b[0] == 0xfe && (b[1] & 0xc0) == 0x80;
}

// 127.0.0.0/8 or ::1. SystemAddress::IsLoopback only knows 127.0.0.1 (and
// counts 0.0.0.0), so the range is checked here on the bytes.
static bool IsLoopbackAddress(const SystemAddress &systemAddress)
{
	if (systemAddress.address.addr4.sin_family == AF_INET)
	{
		return reinterpret_cast<const unsigned char *>(&systemAddress.address.addr4.sin_addr)[0] == 127;
	}
	static const unsigned char ipv6Loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
	return memcmp(&systemAddress.address.addr6.sin6_addr, ipv6Loopback, sizeof(ipv6Loopback)) == 0;
}

int SocketLayer::OrderInternalIds(SystemAddress *addresses, int count)
{
	if (addresses == nullptr || count <= 0)
	{
		return 0;
	}

	std::vector<SystemAddress> ipv4, ipv6;
	for (int i = 0; i < count; ++i)
	{
		const SystemAddress &candidate = addresses[i];
		if (candidate == UNASSIGNED_SYSTEM_ADDRESS || IsLoopbackAddress(candidate))
		{
			continue;
		}
		if (candidate.address.addr4.sin_family == AF_INET)
		{
			ipv4.push_back(candidate);
		}
		else if (candidate.address.addr4.sin_family == AF_INET6 && !candidate.IsIPv4Mapped() && !IsLinkLocalIPv6(candidate))
		{
			ipv6.push_back(candidate);
		}
		// else: link-local IPv6 (useless without a scope id), IPv4-mapped, or not an IP address.
		// Loopback was dropped above: the hostname lookup path can return it, and it is never worth advertising.
	}

	int kept = 0;
	for (const std::vector<SystemAddress> *group : {&ipv4, &ipv6})
	{
		for (const SystemAddress &address : *group)
		{
			if (kept == MAXIMUM_NUMBER_OF_INTERNAL_IDS)
			{
				break;
			}
			addresses[kept++] = address;
		}
	}
	for (int i = kept; i < count; ++i)
	{
		addresses[i] = UNASSIGNED_SYSTEM_ADDRESS;
	}
	return kept;
}

void SocketLayer::SetSocketOptions(__UDPSOCKET__ listenSocket, bool blockingSocket, bool setBroadcast)
{
	int sock_opt = 1;

	// This doubles the max throughput rate
	sock_opt = 1024 * 256;
	setsockopt__(listenSocket, SOL_SOCKET, SO_RCVBUF, (char *) &sock_opt, sizeof(sock_opt));

	// Immediate hard close. Don't linger the socket, or recreating the socket quickly on Vista fails.
	// Fails on some platforms when the socket protocol is not plain UDP

	sock_opt = 0;
	setsockopt__(listenSocket, SOL_SOCKET, SO_LINGER, (char *) &sock_opt, sizeof(sock_opt));

	// This doesn't make much difference: 10% maybe
	// Not supported on console 2
	sock_opt = 1024 * 16;
	setsockopt__(listenSocket, SOL_SOCKET, SO_SNDBUF, (char *) &sock_opt, sizeof(sock_opt));

	if (blockingSocket == false)
	{
#ifdef _WIN32
		unsigned long nonblocking = 1;
		ioctlsocket__(listenSocket, FIONBIO, &nonblocking);
#else
		fcntl(listenSocket, F_SETFL, O_NONBLOCK);
#endif
	}
	if (setBroadcast)
	{
		// Note: Fails when the socket protocol is not plain UDP
		// Set broadcast capable
		sock_opt = 1;
		if (setsockopt__(listenSocket, SOL_SOCKET, SO_BROADCAST, (char *) &sock_opt, sizeof(sock_opt)) == -1)
		{
#if defined(_WIN32) && defined(_DEBUG)
			DWORD dwIOError = GetLastError();
			// On Vista, can get WSAEACCESS (10013)
			// See http://support.microsoft.com/kb/819124
			// http://blogs.msdn.com/wndp/archive/2007/03/19/winsock-so-exclusiveaddruse-on-vista.aspx
			// http://msdn.microsoft.com/en-us/library/ms740621(VS.85).aspx
			LPTSTR messageBuffer;
			FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
			              nullptr, dwIOError, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), // Default language
			              (LPTSTR) &messageBuffer, 0, nullptr);
			// something has gone wrong here...
			RAKNET_DEBUG_TPRINTF(_T("setsockopt__(SO_BROADCAST) failed:Error code - %lu\n%s"), dwIOError, messageBuffer);
			//Free the buffer.
			LocalFree(messageBuffer);
#endif
		}
	}
}

std::string SocketLayer::GetSubNetForSocketAndIp([[maybe_unused]] __UDPSOCKET__ inSock, const std::string &inIpString) // inSock: Windows only; POSIX opens its own query socket
{
	std::string netMaskString;
	std::string ipString;

#if defined(_WIN32)
	INTERFACE_INFO InterfaceList[20];
	unsigned long nBytesReturned;
	if (WSAIoctl(inSock, SIO_GET_INTERFACE_LIST, 0, 0, &InterfaceList,
	             sizeof(InterfaceList), &nBytesReturned, 0, 0) == SOCKET_ERROR)
	{
		return "";
	}

	int nNumInterfaces = nBytesReturned / sizeof(INTERFACE_INFO);

	for (int i = 0; i < nNumInterfaces; ++i)
	{
		sockaddr_in *pAddress;
		pAddress = (sockaddr_in *) &(InterfaceList[i].iiAddress);
		char ip[65];
		inet_ntop(pAddress->sin_family, &pAddress->sin_addr, ip, 65);
		ipString = ip;

		if (inIpString == ipString)
		{
			pAddress = (sockaddr_in *) &(InterfaceList[i].iiNetmask);
			char netmaskIP[65];
			inet_ntop(pAddress->sin_family, &pAddress->sin_addr, netmaskIP, 65);
			netMaskString = netmaskIP;
			return netMaskString;
		}
	}
	return "";
#else

	int fd, fd2;
	fd2 = socket__(AF_INET, SOCK_DGRAM, 0);

	if (fd2 < 0)
	{
		return "";
	}

	struct ifconf ifc;
	char buf[1999];
	ifc.ifc_len = sizeof(buf);
	ifc.ifc_buf = buf;
	if (ioctl(fd2, SIOCGIFCONF, &ifc) < 0)
	{
		close(fd2);
		return "";
	}

	struct ifreq *ifr;
	ifr = ifc.ifc_req;
	int intNum = ifc.ifc_len / sizeof(struct ifreq);
	for (int i = 0; i < intNum; i++)
	{
		char ip[65];
		inet_ntop(AF_INET, &((struct sockaddr_in *) &ifr[i].ifr_addr)->sin_addr, ip, 65);
		ipString = ip;

		if (inIpString == ipString)
		{
			struct ifreq ifr2;
			fd = socket__(AF_INET, SOCK_DGRAM, 0);
			if (fd < 0)
			{
				return "";
			}
			ifr2.ifr_addr.sa_family = AF_INET;

			strncpy_s(ifr2.ifr_name, IFNAMSIZ, ifr[i].ifr_name, IFNAMSIZ - 1);

			ioctl(fd, SIOCGIFNETMASK, &ifr2);

			close(fd);
			close(fd2);
			inet_ntop(AF_INET, &((struct sockaddr_in *) &ifr2.ifr_addr)->sin_addr, ip, 65);
			netMaskString = ip;

			return netMaskString;
		}
	}

	close(fd2);
	return "";
#endif
}

// Every address the host name resolves to, IPv4 and IPv6, unfiltered.
static void GetMyIP_Win32(std::vector<SystemAddress> &found)
{
	char ac[80];
	if (gethostname(ac, sizeof(ac)) == -1)
	{
#if defined(_WIN32)
		DWORD dwIOError = GetLastError();
		LPTSTR messageBuffer;
		FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
		              nullptr, dwIOError, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), // Default language
		              (LPTSTR) &messageBuffer, 0, nullptr);
		// something has gone wrong here...
		RAKNET_DEBUG_TPRINTF(_T("gethostname failed:Error code - %lu\n%s"), dwIOError, messageBuffer);
		//Free the buffer.
		LocalFree(messageBuffer);
#endif
		return;
	}

	struct addrinfo hints;
	struct addrinfo *servinfo = nullptr;
	PrepareAddrInfoHints(&hints);
	if (getaddrinfo(ac, nullptr, &hints, &servinfo) != 0 || servinfo == nullptr)
	{
		return;
	}

	for (struct addrinfo *aip = servinfo; aip != nullptr; aip = aip->ai_next)
	{
		SystemAddress systemAddress;
		if (aip->ai_family == AF_INET)
		{
			memcpy(&systemAddress.address.addr4, aip->ai_addr, sizeof(sockaddr_in));
		}
		else if (aip->ai_family == AF_INET6)
		{
			memcpy(&systemAddress.address.addr6, aip->ai_addr, sizeof(sockaddr_in6));
		}
		else
		{
			continue;
		}
		found.push_back(systemAddress);
	}

	freeaddrinfo(servinfo); // free the linked-list
}

void SocketLayer::GetMyIP(SystemAddress addresses[MAXIMUM_NUMBER_OF_INTERNAL_IDS])
{
	std::vector<SystemAddress> found;
	GetMyIP_Win32(found);
	const int count = OrderInternalIds(found.data(), (int) found.size());

	int index = 0;
	for (; index < count; ++index)
	{
		addresses[index] = found[(size_t) index];
	}
	for (; index < MAXIMUM_NUMBER_OF_INTERNAL_IDS; ++index)
	{
		addresses[index] = UNASSIGNED_SYSTEM_ADDRESS;
	}
}

/*
unsigned short SocketLayer::GetLocalPort(RakNetSocket *s)
{
	SystemAddress sa;
	GetSystemAddress(s,&sa);
	return sa.GetPort();
}
*/

unsigned short SocketLayer::GetLocalPort(__UDPSOCKET__ s)
{
	SystemAddress sa;
	GetSystemAddress(s, &sa);
	return sa.GetPort();
}

void SocketLayer::GetSystemAddress_Old(__UDPSOCKET__ s, SystemAddress *systemAddressOut)
{
	sockaddr_in sa;
	memset(&sa, 0, sizeof(sockaddr_in));
	socklen_t len = sizeof(sa);
	if (getsockname__(s, (sockaddr *) &sa, &len) != 0)
	{
#if defined(_WIN32) && defined(_DEBUG)
		DWORD dwIOError = GetLastError();
		LPTSTR messageBuffer;
		FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
		              nullptr, dwIOError, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), // Default language
		              (LPTSTR) &messageBuffer, 0, nullptr);
		// something has gone wrong here...
		RAKNET_DEBUG_TPRINTF(_T("getsockname failed:Error code - %lu\n%s"), dwIOError, messageBuffer);

		//Free the buffer.
		LocalFree(messageBuffer);
#endif
		*systemAddressOut = UNASSIGNED_SYSTEM_ADDRESS;
		return;
	}

	systemAddressOut->SetPortNetworkOrder(sa.sin_port);
	systemAddressOut->address.addr4.sin_addr.s_addr = sa.sin_addr.s_addr;
}

/*
void SocketLayer::GetSystemAddress_Old ( RakNetSocket *s, SystemAddress *systemAddressOut )
{
	return GetSystemAddress_Old(s->s, systemAddressOut);
}
*/

void SocketLayer::GetSystemAddress(__UDPSOCKET__ s, SystemAddress *systemAddressOut)
{
	socklen_t slen;
	sockaddr_storage ss;
	slen = sizeof(ss);

	if (getsockname__(s, (struct sockaddr *) &ss, &slen) != 0)
	{
#if defined(_WIN32) && defined(_DEBUG)
		DWORD dwIOError = GetLastError();
		LPVOID messageBuffer;
		FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
		              nullptr, dwIOError, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), // Default language
		              (LPTSTR) &messageBuffer, 0, nullptr);
		// something has gone wrong here...
		RAKNET_DEBUG_TPRINTF(_T("getsockname failed:Error code - %lu\n%s"), dwIOError, static_cast<LPTSTR>(messageBuffer));

		//Free the buffer.
		LocalFree(messageBuffer);
#endif
		systemAddressOut->FromString(0);
		return;
	}

	if (ss.ss_family == AF_INET)
	{
		memcpy(&systemAddressOut->address.addr4, (sockaddr_in *) &ss, sizeof(sockaddr_in));
		systemAddressOut->debugPort = ntohs(systemAddressOut->address.addr4.sin_port);

		uint32_t zero = 0;
		if (memcmp(&systemAddressOut->address.addr4.sin_addr.s_addr, &zero, sizeof(zero)) == 0)
		{
			systemAddressOut->SetToLoopback(4);
		}
		//	systemAddressOut->address.addr4.sin_port=ntohs(systemAddressOut->address.addr4.sin_port);
	}
	else
	{
		memcpy(&systemAddressOut->address.addr6, (sockaddr_in6 *) &ss, sizeof(sockaddr_in6));
		systemAddressOut->debugPort = ntohs(systemAddressOut->address.addr6.sin6_port);

		char zero[16];
		memset(zero, 0, sizeof(zero));
		if (memcmp(&systemAddressOut->address.addr6.sin6_addr, &zero, sizeof(zero)) == 0)
		{
			systemAddressOut->SetToLoopback(6);
		}

		//	systemAddressOut->address.addr6.sin6_port=ntohs(systemAddressOut->address.addr6.sin6_port);
	}
}

/*
void SocketLayer::GetSystemAddress ( RakNetSocket *s, SystemAddress *systemAddressOut )
{
	return GetSystemAddress(s->s, systemAddressOut);
}
*/

// void SocketLayer::SetSocketLayerOverride(SocketLayerOverride *_slo)
// {
// 	slo=_slo;
// }

bool SocketLayer::GetFirstBindableIP(char firstBindable[128], int ipProto)
{
	SystemAddress ipList[MAXIMUM_NUMBER_OF_INTERNAL_IDS];
	SocketLayer::GetMyIP(ipList);

	if (ipProto == AF_UNSPEC)
	{
		ipList[0].ToString(false, firstBindable, static_cast<size_t>(128));
		return true;
	}

	// Find the first valid host address
	unsigned int l;
	for (l = 0; l < MAXIMUM_NUMBER_OF_INTERNAL_IDS; l++)
	{
		if (ipList[l] == UNASSIGNED_SYSTEM_ADDRESS)
		{
			break;
		}
		if (ipList[l].GetIPVersion() == 4 && ipProto == AF_INET)
		{
			break;
		}
		if (ipList[l].GetIPVersion() == 6 && ipProto == AF_INET6)
		{
			break;
		}
	}

	if (l == MAXIMUM_NUMBER_OF_INTERNAL_IDS || ipList[l] == UNASSIGNED_SYSTEM_ADDRESS)
	{
		return false;
	}
	// 	RAKNET_DEBUG_PRINTF("%i %i %i %i\n",
	// 		((char*)(&ipList[l].address.addr4.sin_addr.s_addr))[0],
	// 		((char*)(&ipList[l].address.addr4.sin_addr.s_addr))[1],
	// 		((char*)(&ipList[l].address.addr4.sin_addr.s_addr))[2],
	// 		((char*)(&ipList[l].address.addr4.sin_addr.s_addr))[3]
	// 	);
	ipList[l].ToString(false, firstBindable, static_cast<size_t>(128));
	return true;
}
