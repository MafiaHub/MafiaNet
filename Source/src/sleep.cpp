/*
 *  Copyright (c) 2014, Oculus VR, Inc.
 *  All rights reserved.
 *
 *  This source code is licensed under the BSD-style license found in the
 *  RakNet License.txt file in the licenses directory of this source tree. An additional grant 
 *  of patent rights can be found in the RakNet Patents.txt file in the same directory.
 *
 *
 *  Modified work: Copyright (c) 2017-2020, SLikeSoft UG (haftungsbeschränkt)
 *
 *  This source code was modified by SLikeSoft. Modifications are licensed under the MIT-style
 *  license found in the license.txt file in the root directory of this source tree.
 */

#include "mafianet/sleep.h"

#include <chrono>
#include <thread>

void RakSleep(unsigned int ms)
{
	if (ms == 0)
	{
		std::this_thread::yield();
	}
	else
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(ms));
	}
}
