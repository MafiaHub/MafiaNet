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

#include "mafianet/variadic_sql_parser.h"
#include <cstdlib>
#include "mafianet/bit_stream.h"
#include <stdarg.h>

using namespace VariadicSQLParser;

struct TypeMapping
{
	char inputType;
	const char *type;
};

const int NUM_TYPE_MAPPINGS = 7;
TypeMapping typeMappings[NUM_TYPE_MAPPINGS] =
    {
        {'i', "int"},
        {'d', "int"},
        {'s', "text"},
        {'b', "bool"},
        {'f', "numeric"},
        {'g', "double precision"},
        {'a', "bytea"},
};

unsigned int GetTypeMappingIndex(char c)
{
	unsigned int i;
	for (i = 0; i < (unsigned int) NUM_TYPE_MAPPINGS; i++)
	{
		if (typeMappings[i].inputType == c)
		{
			return i;
		}
	}
	return (unsigned int) -1;
}

const char *VariadicSQLParser::GetTypeMappingAtIndex(int i)
{
	return typeMappings[i].type;
}

void VariadicSQLParser::GetTypeMappingIndices(const char *format, std::vector<IndexAndType> &indices)
{
	bool previousCharWasPercentSign;
	unsigned int i;
	unsigned int typeMappingIndex;
	indices.clear();
	unsigned int len = (unsigned int) strlen(format);
	previousCharWasPercentSign = false;
	for (i = 0; i < len; i++)
	{
		if (previousCharWasPercentSign == true)
		{
			typeMappingIndex = GetTypeMappingIndex(format[i]);
			if (typeMappingIndex != (unsigned int) -1)
			{
				IndexAndType iat;
				iat.strIndex = i - 1;
				iat.typeMappingIndex = typeMappingIndex;
				indices.push_back(iat);
			}
		}

		previousCharWasPercentSign = format[i] == '%';
	}
}

void VariadicSQLParser::ExtractArguments(va_list argptr, const std::vector<IndexAndType> &indices, char ***argumentBinary, int **argumentLengths)
{
	if (indices.empty())
	{
		return;
	}

	size_t i;
	*argumentBinary = new char *[indices.size()];
	*argumentLengths = new int[indices.size()];

	char **paramData = *argumentBinary;
	int *paramLength = *argumentLengths;

	int variadicArgIndex;
	for (variadicArgIndex = 0, i = 0; i < indices.size(); i++, variadicArgIndex++)
	{
		switch (typeMappings[indices[i].typeMappingIndex].inputType)
		{
		case 'i':
		case 'd':
		{
			int val = va_arg(argptr, int);
			paramLength[i] = sizeof(val);
			paramData[i] = (char *) std::malloc(paramLength[i]);
			memcpy(paramData[i], &val, paramLength[i]);
			if (MafiaNet::BitStream::IsNetworkOrder() == false)
			{
				MafiaNet::BitStream::ReverseBytesInPlace((unsigned char *) paramData[i], paramLength[i]);
			}
		}
		break;
		case 's':
		{
			char *val = va_arg(argptr, char *);
			paramLength[i] = (int) strlen(val);
			paramData[i] = (char *) std::malloc(paramLength[i] + 1);
			memcpy(paramData[i], val, paramLength[i] + 1);
		}
		break;
		case 'b':
		{
			bool val = (va_arg(argptr, int) != 0);
			paramLength[i] = sizeof(val);
			paramData[i] = (char *) std::malloc(paramLength[i]);
			memcpy(paramData[i], &val, paramLength[i]);
			if (MafiaNet::BitStream::IsNetworkOrder() == false)
			{
				MafiaNet::BitStream::ReverseBytesInPlace((unsigned char *) paramData[i], paramLength[i]);
			}
		}
		break;
			/*
		case 'f':
			{
				// On MSVC at least, this only works with double as the 2nd param
				float val = (float) va_arg( argptr, double );
				//float val = va_arg( argptr, float );
				paramLength[i]=sizeof(val);
				paramData[i]=(char*) std::malloc(paramLength[i]);
				memcpy(paramData[i], &val, paramLength[i]);
				if (MafiaNet::BitStream::IsNetworkOrder()==false) MafiaNet::BitStream::ReverseBytesInPlace((unsigned char*) paramData[i], paramLength[i]);
			}
			break;
			*/
		// On MSVC at least, this only works with double as the 2nd param
		case 'f':
		case 'g':
		{
			double val = va_arg(argptr, double);
			paramLength[i] = sizeof(val);
			paramData[i] = (char *) std::malloc(paramLength[i]);
			memcpy(paramData[i], &val, paramLength[i]);
			if (MafiaNet::BitStream::IsNetworkOrder() == false)
			{
				MafiaNet::BitStream::ReverseBytesInPlace((unsigned char *) paramData[i], paramLength[i]);
			}
		}
		break;
		case 'a':
		{
			char *val = va_arg(argptr, char *);
			paramLength[i] = va_arg(argptr, unsigned int);
			paramData[i] = (char *) std::malloc(paramLength[i]);
			memcpy(paramData[i], val, paramLength[i]);
		}
		break;
		}
	}
}

void VariadicSQLParser::FreeArguments(const std::vector<IndexAndType> &indices, char **argumentBinary, int *argumentLengths)
{
	if (indices.empty())
	{
		return;
	}

	size_t i;
	for (i = 0; i < indices.size(); i++)
	{
		std::free(argumentBinary[i]);
	}
	delete[] argumentBinary;
	delete[] argumentLengths;
}
