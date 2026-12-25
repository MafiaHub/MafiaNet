/*
 *  Original work: Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2017, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

/// \file
/// \brief Contains WebGameList, a client for communicating with a HTTP list of game servers
///
/// Creative Commons Licensees are subject to the
/// license found at
/// http://creativecommons.org/licenses/by-nc/2.5/
/// Single application licensees are subject to the license found at
/// http://www.jenkinssoftware.com/SingleApplicationLicense.html
/// Custom license users are subject to the terms therein.
/// GPL license users are subject to the GNU General Public
/// License as published by the Free Software Foundation

#include "PHPDirectoryServer2.h"
#include "mafianet/http_connection.h"
#include "mafianet/sleep.h"
#include <string>
#include "mafianet/types.h"
#include "mafianet/get_time.h"
#include "mafianet/assert.h"
#include <cstddef>
#include <cstring>
#include <iterator>
#include <cstdlib>
#include <cstdio>
#include "mafianet/itoa.h"

// Column with this header contains the name of the game, passed to UploadTable()
static const char *GAME_NAME_COMMAND = "__GAME_NAME";
// Column with this header contains the port of the game, passed to UploadTable()
static const char *GAME_PORT_COMMAND = "__GAME_PORT";
// Column with this header contains the IP address of the game, passed to UploadTable()
static const char *SYSTEM_ADDRESS_COMMAND = "_System_Address";
// Returned from the PHP server indicating when this row was last updated.
static const char *LAST_UPDATE_COMMAND = "__SEC_AFTER_EPOCH_SINCE_LAST_UPDATE";

using namespace MafiaNet;

PHPDirectoryServer2::PHPDirectoryServer2()
    : nextRepost(0)
{
}

PHPDirectoryServer2::~PHPDirectoryServer2()
{
}

void PHPDirectoryServer2::Init(HTTPConnection *_http, const char *_path)
{
	http = _http;
	pathToPHP = _path;
}

void PHPDirectoryServer2::SetField(std::string columnName, std::string value)
{
	if (columnName.empty())
	{
		return;
	}

	if (columnName == GAME_NAME_COMMAND ||
	    columnName == GAME_PORT_COMMAND ||
	    columnName == LAST_UPDATE_COMMAND)
	{
		RakAssert("PHPDirectoryServer2::SetField attempted to set reserved column name" && 0);
		return;
	}

	fields[columnName] = value;
}

unsigned int PHPDirectoryServer2::GetFieldCount(void) const
{
	return static_cast<unsigned int>(fields.size());
}

void PHPDirectoryServer2::GetField(unsigned int index, std::string &columnName, std::string &value)
{
	RakAssert(index < fields.size());
	const auto field = std::next(fields.begin(), static_cast<std::ptrdiff_t>(index));
	columnName = field->first;
	value = field->second;
}

void PHPDirectoryServer2::SetFields(MafiaNet::Table *table)
{
	ClearFields();

	unsigned columnIndex, rowIndex;
	MafiaNet::Table::Row *row;

	for (rowIndex = 0; rowIndex < table->GetRowCount(); rowIndex++)
	{
		row = table->GetRowByIndex(rowIndex, 0);
		for (columnIndex = 0; columnIndex < table->GetColumnCount(); columnIndex++)
		{
			SetField(table->ColumnName(columnIndex), row->cells[columnIndex]->ToString(table->GetColumnType(columnIndex)));
		}
	}
}

void PHPDirectoryServer2::ClearFields(void)
{
	fields.clear();
	nextRepost = 0;
}

void PHPDirectoryServer2::UploadTable(std::string uploadPassword, std::string gameName, unsigned short gamePort, bool autoRepost)
{
	gameNameParam = gameName;
	gamePortParam = gamePort;
	currentOperation = "";
	currentOperation = "?query=upload&uploadPassword=";
	currentOperation += uploadPassword;
	SendOperation();

	if (autoRepost)
	{
		nextRepost = MafiaNet::GetTimeMS() + 50000;
	}
	else
	{
		nextRepost = 0;
	}
}

void PHPDirectoryServer2::DownloadTable(std::string downloadPassword)
{
	currentOperation = "?query=download&downloadPassword=";
	currentOperation += downloadPassword;
	SendOperation();
}

void PHPDirectoryServer2::UploadAndDownloadTable(std::string uploadPassword, std::string downloadPassword, std::string gameName, unsigned short gamePort, bool autoRepost)
{
	gameNameParam = gameName;
	gamePortParam = gamePort;
	currentOperation = "?query=upDown&downloadPassword=";
	currentOperation += downloadPassword;
	currentOperation += "&uploadPassword=";
	currentOperation += uploadPassword;

	SendOperation();

	if (autoRepost)
	{
		nextRepost = MafiaNet::GetTimeMS() + 50000;
	}
	else
	{
		nextRepost = 0;
	}
}

HTTPReadResult PHPDirectoryServer2::ProcessHTTPRead(std::string httpRead)
{
	const char *c = (const char *) httpRead.c_str(); // current position
	HTTPReadResult resultCode = HTTP_RESULT_EMPTY;

	lastDownloadedTable.Clear();

	if (*c == '\n')
	{
		c++;
	}
	char buff[256];
	int buffIndex;
	bool isCommand = true;
	std::vector<std::string> columns;
	std::vector<std::string> values;
	std::string curString;
	bool isComment = false;
	buffIndex = 0;
	while (c && *c)
	{
		// 3 is comment
		if (*c == '\003')
		{
			isComment = !isComment;
			c++;
			continue;
		}
		if (isComment)
		{
			c++;
			continue;
		}

		// 1 or 2 separates fields
		// 4 separates rows
		if (*c == '\001')
		{
			if (isCommand)
			{
				buff[buffIndex] = 0;
				columns.push_back(std::string(buff));
				isCommand = false;
				if (buff[0] != 0)
				{
					resultCode = HTTP_RESULT_GOT_TABLE;
				}
			}
			else
			{
				buff[buffIndex] = 0;
				values.push_back(std::string(buff));
				isCommand = true;
			}
			buffIndex = 0;
		}
		else if (*c == '\002')
		{
			buff[buffIndex] = 0;
			buffIndex = 0;
			values.push_back(std::string(buff));
			isCommand = true;
			PushColumnsAndValues(columns, values);
			columns.clear();
			values.clear();
		}
		else
		{
			if (buffIndex < 256 - 1)
			{
				buff[buffIndex++] = *c;
			}
		}
		c++;
	}
	if (buff[0] && columns.size() == values.size() + 1)
	{
		buff[buffIndex] = 0;
		values.push_back(std::string(buff));
	}

	PushColumnsAndValues(columns, values);

	return resultCode;
}

void PHPDirectoryServer2::PushColumnsAndValues(std::vector<std::string> &columns, std::vector<std::string> &values)
{
	MafiaNet::Table::Row *row = 0;

	unsigned int i;
	for (i = 0; i < columns.size() && i < values.size(); i++)
	{
		if (columns[i].empty() == false)
		{
			unsigned col = lastDownloadedTable.ColumnIndex(columns[i].c_str());
			if (col == (unsigned) -1)
			{
				col = lastDownloadedTable.AddColumn(columns[i].c_str(), MafiaNet::Table::STRING);
			}

			if (row == 0)
			{
				row = lastDownloadedTable.AddRow(lastDownloadedTable.GetAvailableRowId());
			}
			row->UpdateCell(col, values[i].c_str());
		}
	}
}

const MafiaNet::Table *PHPDirectoryServer2::GetLastDownloadedTable(void) const
{
	return &lastDownloadedTable;
}

void PHPDirectoryServer2::SendOperation(void)
{
	std::string outgoingMessageBody;
	char buff[64];

	outgoingMessageBody += GAME_PORT_COMMAND;
	outgoingMessageBody += '\001';
	outgoingMessageBody += Itoa(gamePortParam, buff, 10);
	outgoingMessageBody += '\001';
	outgoingMessageBody += GAME_NAME_COMMAND;
	outgoingMessageBody += '\001';
	outgoingMessageBody += gameNameParam;

	for (const auto &field : fields)
	{
		outgoingMessageBody += '\001';
		outgoingMessageBody += field.first;
		outgoingMessageBody += '\001';
		constexpr char hex[] = "0123456789ABCDEF";
		for (unsigned char c : field.second)
		{
			if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
			{
				outgoingMessageBody += static_cast<char>(c);
			}
			else
			{
				outgoingMessageBody += '%';
				outgoingMessageBody += hex[c >> 4];
				outgoingMessageBody += hex[c & 15];
			}
		}
	}

	std::string postURL;
	postURL += pathToPHP;
	postURL += currentOperation;
	http->Post(postURL.c_str(), outgoingMessageBody.c_str(), "application/x-www-form-urlencoded");
}

void PHPDirectoryServer2::Update(void)
{
	if (http->IsBusy())
	{
		return;
	}

	if (nextRepost == 0 || fields.size() == 0)
	{
		return;
	}

	MafiaNet::TimeMS time = GetTimeMS();

	// Entry deletes itself after 60 seconds, so keep reposting if set to do so
	if (time > nextRepost)
	{
		nextRepost = MafiaNet::GetTimeMS() + 50000;
		SendOperation();
	}
}
