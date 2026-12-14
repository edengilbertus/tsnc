// Copyright (C) 2026 Intel Corporation

// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"),
// to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense,
// and/or sell copies of the Software, and to permit persons to whom
// the Software is furnished to do so, subject to the following conditions:

// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.

// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
// THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
// OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
// ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
// OR OTHER DEALINGS IN THE SOFTWARE.

#include "tsnc_timer.h"

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    include <windows.h>

void tsncTimerStart(TsncTimer* timer)
{
    QueryPerformanceFrequency((LARGE_INTEGER*)&timer->frequency);
    QueryPerformanceCounter((LARGE_INTEGER*)&timer->startCounter);
}

uint64_t tsncTimerStop(TsncTimer* timer)
{
    LARGE_INTEGER endCounter;
    int64_t       elapsedCounts;
    uint64_t      elapsedNs;

    QueryPerformanceCounter(&endCounter);

    LARGE_INTEGER* start     = (LARGE_INTEGER*)&timer->startCounter;
    LARGE_INTEGER* frequency = (LARGE_INTEGER*)&timer->frequency;
    elapsedCounts            = endCounter.QuadPart - start->QuadPart;
    elapsedNs                = (uint64_t)(((double)elapsedCounts * 1000000000.0) / (double)frequency->QuadPart);

    return elapsedNs;
}
#else
#    include <time.h>

static uint64_t tsncTimerNowNanoseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

void tsncTimerStart(TsncTimer* timer)
{
    timer->frequency    = 1000000000ull;
    timer->startCounter = tsncTimerNowNanoseconds();
}

uint64_t tsncTimerStop(TsncTimer* timer)
{
    return tsncTimerNowNanoseconds() - timer->startCounter;
}
#endif  // #ifdef _WIN32
