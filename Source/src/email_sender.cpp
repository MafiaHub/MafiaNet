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

#include "mafianet/native_feature_includes.h"
#include <cstring>
#include <cstdlib>
#if _RAKNET_SUPPORT_EmailSender == 1 && _RAKNET_SUPPORT_TCPInterface == 1 && _RAKNET_SUPPORT_FileOperations == 1

// Useful sites
// http://www.faqs.org\rfcs\rfc2821.html
// http://www2.rad.com\networks/1995/mime/examples.htm

#include "mafianet/email_sender.h"
#include "mafianet/tcp_interface.h"
#include "mafianet/get_time.h"
#include "mafianet/rand.h"
#include "mafianet/file_list.h"
#include "mafianet/bit_stream.h"
#include "mafianet/base64_encoder.h"
#include <stdio.h>
#include "mafianet/linux_adapter.h"
#include "mafianet/osx_adapter.h"


#include "mafianet/sleep.h"

using namespace MafiaNet;


STATIC_FACTORY_DEFINITIONS(EmailSender, EmailSender);

const char *EmailSender::Send(const char *hostAddress, unsigned short hostPort, const char *sender, const char *recipient, const char *senderName, const char *recipientName, const char *subject, const char *body, FileList *attachedFiles, bool doPrintf, const char *password)
{
	(void) password; // SMTP authentication needs TLS, which is not supported, so the password is ignored.
	if (attachedFiles)
	{
		for (const auto &file : attachedFiles->fileList)
		{
			if (!file.data && file.dataLengthBytes != 0)
			{
				return "Missing email attachment data";
			}
		}
	}
	MafiaNet::Packet *packet;
	char query[1024];
	TCPInterface tcpInterface;
	SystemAddress emailServer;
	if (tcpInterface.Start(0, 0) == false)
	{
		return "Unknown error starting TCP";
	}
	emailServer = tcpInterface.Connect(hostAddress, hostPort, true);
	if (emailServer == UNASSIGNED_SYSTEM_ADDRESS)
	{
		return "Failed to connect to host";
	}
	MafiaNet::TimeMS timeoutTime = MafiaNet::GetTimeMS() + 3000;
	packet = 0;
	while (MafiaNet::GetTimeMS() < timeoutTime)
	{
		packet = tcpInterface.Receive();
		if (packet)
		{
			if (doPrintf)
			{
				RAKNET_DEBUG_PRINTF("%s", packet->data);
				tcpInterface.DeallocatePacket(packet);
			}
			break;
		}
		RakSleep(250);
	}

	if (packet == 0)
	{
		return "Timeout while waiting for initial data from server.";
	}

	tcpInterface.Send("EHLO\r\n", 6, emailServer, false);
	const char *response;
	response = GetResponse(&tcpInterface, emailServer, doPrintf);
	if (response != 0)
	{
		return response;
	}

	if (sender)
	{
		sprintf_s(query, "MAIL From: <%s>\r\n", sender);
	}
	else
	{
		sprintf_s(query, "MAIL From: <>\r\n");
	}
	tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);
	response = GetResponse(&tcpInterface, emailServer, doPrintf);
	if (response != 0)
	{
		return response;
	}

	if (recipient)
	{
		sprintf_s(query, "RCPT TO: <%s>\r\n", recipient);
	}
	else
	{
		sprintf_s(query, "RCPT TO: <>\r\n");
	}
	tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);
	response = GetResponse(&tcpInterface, emailServer, doPrintf);
	if (response != 0)
	{
		return response;
	}

	tcpInterface.Send("DATA\r\n", (unsigned int) strlen("DATA\r\n"), emailServer, false);

	// Wait for 354...

	response = GetResponse(&tcpInterface, emailServer, doPrintf);
	if (response != 0)
	{
		return response;
	}

	if (subject)
	{
		sprintf_s(query, "Subject: %s\r\n", subject);
		tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);
	}
	if (senderName)
	{
		sprintf_s(query, "From: %s\r\n", senderName);
		tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);
	}
	if (recipientName)
	{
		sprintf_s(query, "To: %s\r\n", recipientName);
		tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);
	}

	const int boundarySize = 60;
	char boundary[boundarySize + 1];
	int i, j;
	if (attachedFiles && attachedFiles->fileList.size())
	{
		rakNetRandom.SeedMT((unsigned int) MafiaNet::GetTimeMS());
		// Random multipart message boundary
		for (i = 0; i < boundarySize; i++)
		{
			boundary[i] = Base64Map()[rakNetRandom.RandomMT() % 64];
		}
		boundary[boundarySize] = 0;
	}

	sprintf_s(query, "MIME-version: 1.0\r\n");
	tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);

	if (attachedFiles && attachedFiles->fileList.size())
	{
		sprintf_s(query, "Content-type: multipart/mixed; BOUNDARY=\"%s\"\r\n\r\n", boundary);
		tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);

		sprintf_s(query, "This is a multi-part message in MIME format.\r\n\r\n--%s\r\n", boundary);
		tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);
	}

	sprintf_s(query, "Content-Type: text/plain; charset=\"US-ASCII\"\r\n\r\n");
	tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);

	// Write the body of the email, doing some lame shitty shit where I have to make periods at the start of a newline have a second period.
	char *newBody;
	int bodyLength;
	bodyLength = (int) strlen(body);
	newBody = (char *) std::malloc(bodyLength * 3);
	if (bodyLength >= 0)
	{
		newBody[0] = body[0];
	}
	for (i = 1, j = 1; i < bodyLength; i++)
	{
		// Transform \n . \r \n into \n . . \r \n
		if (i < bodyLength - 2 &&
		    body[i - 1] == '\n' &&
		    body[i + 0] == '.' &&
		    body[i + 1] == '\r' &&
		    body[i + 2] == '\n')
		{
			newBody[j++] = '.';
			newBody[j++] = '.';
			newBody[j++] = '\r';
			newBody[j++] = '\n';
			i += 2;
		}
		// Transform \n . . \r \n into \n . . . \r \n
		// Having to process .. is a bug in the mail server - the spec says ONLY \r\n.\r\n should be transformed
		else if (i <= bodyLength - 3 &&
		         body[i - 1] == '\n' &&
		         body[i + 0] == '.' &&
		         body[i + 1] == '.' &&
		         body[i + 2] == '\r' &&
		         body[i + 3] == '\n')
		{
			newBody[j++] = '.';
			newBody[j++] = '.';
			newBody[j++] = '.';
			newBody[j++] = '\r';
			newBody[j++] = '\n';
			i += 3;
		}
		// Transform \n . \n into \n . . \r \n (this is a bug in the mail server - the spec says do not count \n alone but it does)
		else if (i < bodyLength - 1 &&
		         body[i - 1] == '\n' &&
		         body[i + 0] == '.' &&
		         body[i + 1] == '\n')
		{
			newBody[j++] = '.';
			newBody[j++] = '.';
			newBody[j++] = '\r';
			newBody[j++] = '\n';
			i += 1;
		}
		// Transform \n . . \n into \n . . . \r \n (this is a bug in the mail server - the spec says do not count \n alone but it does)
		// In fact having to process .. is a bug too - because the spec says ONLY \r\n.\r\n should be transformed
		else if (i <= bodyLength - 2 &&
		         body[i - 1] == '\n' &&
		         body[i + 0] == '.' &&
		         body[i + 1] == '.' &&
		         body[i + 2] == '\n')
		{
			newBody[j++] = '.';
			newBody[j++] = '.';
			newBody[j++] = '.';
			newBody[j++] = '\r';
			newBody[j++] = '\n';
			i += 2;
		}
		else
		{
			newBody[j++] = body[i];
		}
	}

	newBody[j++] = '\r';
	newBody[j++] = '\n';
	tcpInterface.Send(newBody, j, emailServer, false);

	std::free(newBody);

	if (attachedFiles && attachedFiles->fileList.size())
	{
		for (const auto &file : attachedFiles->fileList)
		{
			// Write boundary
			sprintf_s(query, "\r\n--%s\r\n", boundary);
			tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);

			sprintf_s(query, "Content-Type: APPLICATION/Octet-Stream; SizeOnDisk=%u; name=\"%s\"\r\nContent-Transfer-Encoding: BASE64\r\nContent-Description: %s\r\n\r\n", file.dataLengthBytes, file.filename.c_str(), file.filename.c_str());
			tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);

			std::string_view remaining(file.data ? file.data : "", file.dataLengthBytes);
			// Encode whole MIME lines per batch so only the last batch can contain padding.
			constexpr size_t batchBytes = 57 * 256;
			do
			{
				const auto batch = remaining.substr(0, batchBytes);
				const std::string encoded = EncodeBase64(batch, Base64Format::Mime);
				tcpInterface.Send(encoded.data(), static_cast<unsigned int>(encoded.size()), emailServer, false);
				remaining.remove_prefix(batch.size());
			} while (!remaining.empty());
		}

		// Write last boundary
		sprintf_s(query, "\r\n--%s--\r\n", boundary);
		tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);
	}


	sprintf_s(query, "\r\n.\r\n");
	tcpInterface.Send(query, (unsigned int) strlen(query), emailServer, false);
	response = GetResponse(&tcpInterface, emailServer, doPrintf);
	if (response != 0)
	{
		return response;
	}

	tcpInterface.Send("QUIT\r\n", (unsigned int) strlen("QUIT\r\n"), emailServer, false);

	RakSleep(30);
	if (doPrintf)
	{
		packet = tcpInterface.Receive();
		while (packet)
		{
			RAKNET_DEBUG_PRINTF("%s", packet->data);
			tcpInterface.DeallocatePacket(packet);
			packet = tcpInterface.Receive();
		}
	}
	tcpInterface.Stop();
	return 0; // Success
}

const char *EmailSender::GetResponse(TCPInterface *tcpInterface, const SystemAddress &emailServer, bool doPrintf)
{
	MafiaNet::Packet *packet;
	MafiaNet::TimeMS timeout;
	timeout = MafiaNet::GetTimeMS() + 5000;
	for (;;)
	{
		if (tcpInterface->HasLostConnection() == emailServer)
		{
			return "Connection to server lost.";
		}
		packet = tcpInterface->Receive();
		if (packet)
		{
			if (doPrintf)
			{
				RAKNET_DEBUG_PRINTF("%s", packet->data);
			}
			if (strstr((const char *) packet->data, "235"))
			{
				return 0; // Authentication accepted
			}
			if (strstr((const char *) packet->data, "354"))
			{
				return 0; // Go ahead
			}
			if (strstr((const char *) packet->data, "250"))
			{
				return 0; // OK
			}
			if (strstr((const char *) packet->data, "550"))
			{
				return "Failed on error code 550";
			}
			if (strstr((const char *) packet->data, "553"))
			{
				return "Failed on error code 553";
			}
		}
		if (MafiaNet::GetTimeMS() > timeout)
		{
			return "Timed out";
		}
		RakSleep(100);
	}
}


#endif // _RAKNET_SUPPORT_*
