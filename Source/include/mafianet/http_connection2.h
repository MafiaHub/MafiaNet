/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2016-2017, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

/// \file http_connection2.h
/// \brief Contains HTTPConnection2, used to communicate with web servers
///

#include <cstddef>
#include <type_traits>

#include "mafianet/native_feature_includes.h"
#if _RAKNET_SUPPORT_HTTPConnection2 == 1 && _RAKNET_SUPPORT_TCPInterface == 1

#ifndef __HTTP_CONNECTION_2
#define __HTTP_CONNECTION_2

#include "mafianet/export.h"
#include <string>
#include "mafianet/types.h"
#include "mafianet/plugin_interface2.h"
#include "mafianet/simple_mutex.h"

#include <deque>
#include <vector>

namespace MafiaNet
{
/// Forward declarations
class TCPInterface;
struct SystemAddress;

namespace detail
{
/// \internal Where the reading of a chunked HTTP response is, from one segment to the next.
struct ChunkedBody
{
	enum Phase
	{
		Header,  ///< before the end of the response header
		Size,    ///< in a chunk-size line
		Data,    ///< in the data of a chunk
		DataEnd, ///< in the line end that follows the data of a chunk
		Done     ///< after the last chunk
	};
	Phase phase = Header;
	size_t remaining = 0; ///< bytes of the current chunk still to come
	std::string pending;  ///< the start of a header or of a size line whose end has not arrived
};
/// \internal Reads the next \a length bytes of a chunked HTTP response, cut anywhere, and appends to \a body the chunk data they hold.
/// Reads nothing past \a length. A chunk size of 0, or a line that is not a chunk size, ends the body.
/// \return true once the body has ended
RAK_DLL_EXPORT bool ReadChunkedBody(ChunkedBody &state, const char *segment, size_t length, std::string &body);
} // namespace detail

/// \brief Use HTTPConnection2 to communicate with a web server.
/// \details Start an instance of TCPInterface via the Start() command.
/// This class will handle connecting to transmit a request
class RAK_DLL_EXPORT HTTPConnection2 : public PluginInterface2
{
public:
	// GetInstance() and DestroyInstance(instance*)
	STATIC_FACTORY_DECLARATIONS(HTTPConnection2)

	HTTPConnection2();
	virtual ~HTTPConnection2();

	/// \brief Connect to, then transmit a request to a TCP based server
	/// \param[in] tcp An instance of TCPInterface that previously had TCPInterface::Start() called
	/// \param[in] stringToTransmit HTTP request text, including headers and body
	/// \param[in] host The IP address to connect to
	/// \param[in] port The port to connect to
	/// \param[in] ipVersion 4 for IPV4, 6 for IPV6
	/// \param[in] useAddress Assume we are connected to this address and send to it, rather than do a lookup
	/// \param[in] userData
	/// \return false if host is not a valid IP address or domain name
	bool TransmitRequest(const char *stringToTransmit, const char *host, unsigned short port = 80, int ipVersion = 4, SystemAddress useAddress = UNASSIGNED_SYSTEM_ADDRESS, void *userData = 0);

	/// The former `bool useSSL` parameter (HTTPS was removed). Deleted so that a call written for the old
	/// signature, such as TransmitRequest(request, host, 443, true), fails to compile instead of silently
	/// passing the bool as \a ipVersion.
	/// A template constrained to exactly `bool`, so that an unsigned, long or size_t fourth argument still selects
	/// the \a ipVersion overload (those convert to int and to bool with the same rank and would be ambiguous).
	template <class B, std::enable_if_t<std::is_same_v<B, bool>, int> = 0>
	bool TransmitRequest(const char *stringToTransmit, const char *host, unsigned short port, B useSSL, SystemAddress useAddress = UNASSIGNED_SYSTEM_ADDRESS, void *userData = 0) = delete;

	/// \brief Check for and return a response from a prior call to TransmitRequest()
	/// As TCP is stream based, you may get a webserver reply over several calls to TCPInterface::Receive()
	/// HTTPConnection2 will store Packet::data and return the response to you either when the connection to the webserver is lost, or enough data has been received()
	/// This will only potentially return true after a call to ProcessTCPPacket() or OnLostConnection()
	/// \param[out] stringTransmitted The original string transmitted
	/// \param[out] hostTransmitted The parameter of the same name passed to TransmitRequest()
	/// \param[out] responseReceived The response, if any
	/// \param[out] hostReceived The SystemAddress from ProcessTCPPacket() or OnLostConnection()
	/// \param[out] contentOffset The offset from the start of responseReceived to the data body. Equivalent to searching for \r\n\r\n in responseReceived.
	/// \param[out] userData Whatever you passed to TransmitRequest
	/// \return true if there was a response. false if not.
	bool GetResponse(std::string &stringTransmitted, std::string &hostTransmitted, std::string &responseReceived, SystemAddress &hostReceived, ptrdiff_t &contentOffset, void **userData);
	bool GetResponse(std::string &stringTransmitted, std::string &hostTransmitted, std::string &responseReceived, SystemAddress &hostReceived, ptrdiff_t &contentOffset);

	/// \brief Return if any requests are pending
	bool IsBusy(void) const;

	/// \brief Return if any requests are waiting to be read by the user
	bool HasResponse(void) const;

	struct Request
	{
		std::string stringToTransmit;
		std::string stringReceived;
		std::string host;
		SystemAddress hostEstimatedAddress;
		SystemAddress hostCompletedAddress;
		unsigned short port;
		ptrdiff_t contentOffset;
		int contentLength;
		int ipVersion;
		void *userData;
		bool chunked;
		detail::ChunkedBody chunkedBody;
	};

	/// \internal
	virtual PluginReceiveResult OnReceive(Packet *packet);
	virtual void OnClosedConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID, PI2_LostConnectionReason lostConnectionReason);
	virtual void OnNewConnection(const SystemAddress &systemAddress, RakNetGUID rakNetGUID, bool isIncoming);
	virtual void OnFailedConnectionAttempt(Packet *packet, PI2_FailedConnectionAttemptReason failedConnectionAttemptReason);

protected:
	bool IsConnected(SystemAddress sa);
	void SendRequest(Request *request);
	void RemovePendingRequest(SystemAddress sa);
	void SendNextPendingRequest(void);
	void SendPendingRequestToConnectedSystem(SystemAddress sa);

	std::deque<Request *> pendingRequests;
	std::vector<Request *> sentRequests;
	std::vector<Request *> completedRequests;

	SimpleMutex pendingRequestsMutex, sentRequestsMutex, completedRequestsMutex;
};


} // namespace MafiaNet

#endif

#endif // _RAKNET_SUPPORT_*
