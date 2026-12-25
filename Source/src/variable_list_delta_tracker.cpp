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

#include "mafianet/variable_list_delta_tracker.h"
#include <cstdlib>

using namespace MafiaNet;

VariableListDeltaTracker::VariableListDeltaTracker()
{
	nextWriteIndex = 0;
}

VariableListDeltaTracker::~VariableListDeltaTracker()
{
	unsigned int i;
	for (i = 0; i < variableList.size(); i++)
	{
		std::free(variableList[i].lastData);
	}
}

// Call before using a series of WriteVar
void VariableListDeltaTracker::StartWrite(void)
{
	nextWriteIndex = 0;
}

void VariableListDeltaTracker::FlagDirtyFromBitArray(unsigned char *bArray)
{
	unsigned short readOffset = 0;
	for (readOffset = 0; readOffset < variableList.size(); readOffset++)
	{
		bool result = (bArray[readOffset >> 3] & (0x80 >> (readOffset & 7))) != 0;

		if (result == true)
		{
			variableList[readOffset].isDirty = true;
		}
	}
}

VariableListDeltaTracker::VariableLastValueNode::VariableLastValueNode()
{
	lastData = 0;
}

VariableListDeltaTracker::VariableLastValueNode::VariableLastValueNode(const unsigned char *data, int _byteLength)
{
	lastData = (char *) std::malloc(_byteLength);
	memcpy(lastData, data, _byteLength);
	byteLength = _byteLength;
	isDirty = false;
}

VariableListDeltaTracker::VariableLastValueNode::~VariableLastValueNode()
{
}
