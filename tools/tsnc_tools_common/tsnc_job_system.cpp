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

#include "tsnc_job_system.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#    include <windows.h>
#else
// Minimal POSIX mapping of the Win32 threading primitives used below.
#    include <pthread.h>

typedef pthread_t       HANDLE;
typedef pthread_mutex_t CRITICAL_SECTION;
typedef pthread_cond_t  CONDITION_VARIABLE;
typedef uint32_t        DWORD;
typedef void*           LPVOID;
#    define WINAPI
#    define INFINITE (0xFFFFFFFFu)
#    define TRUE     (1)

#    define InitializeCriticalSection(lock)          pthread_mutex_init((lock), NULL)
#    define DeleteCriticalSection(lock)              pthread_mutex_destroy((lock))
#    define EnterCriticalSection(lock)               pthread_mutex_lock((lock))
#    define LeaveCriticalSection(lock)               pthread_mutex_unlock((lock))
#    define InitializeConditionVariable(cond)        pthread_cond_init((cond), NULL)
#    define SleepConditionVariableCS(cond, lock, ms) pthread_cond_wait((cond), (lock))
#    define WakeConditionVariable(cond)              pthread_cond_signal((cond))
#    define WakeAllConditionVariable(cond)           pthread_cond_broadcast((cond))
#    define CloseHandle(handle)                      ((void)(handle))

typedef DWORD(WINAPI* TsncThreadStartRoutine)(LPVOID);

typedef struct TsncThreadTrampoline
{
    TsncThreadStartRoutine routine;
    LPVOID                 parameter;
} TsncThreadTrampoline;

static void* tsncThreadTrampoline(void* argument)
{
    TsncThreadTrampoline trampoline = *(TsncThreadTrampoline*)argument;
    free(argument);
    trampoline.routine(trampoline.parameter);
    return NULL;
}

static HANDLE CreateThread(void* attributes, size_t stackSize, TsncThreadStartRoutine routine, LPVOID parameter, DWORD flags, DWORD* threadId)
{
    (void)attributes;
    (void)stackSize;
    (void)flags;
    (void)threadId;

    HANDLE                thread     = {};
    TsncThreadTrampoline* trampoline = (TsncThreadTrampoline*)malloc(sizeof(TsncThreadTrampoline));
    if (!trampoline)
        abort();
    trampoline->routine   = routine;
    trampoline->parameter = parameter;
    if (pthread_create(&thread, NULL, tsncThreadTrampoline, trampoline) != 0)
        abort();
    return thread;
}

static void WaitForMultipleObjects(uint32_t count, const HANDLE* threads, int waitAll, DWORD milliseconds)
{
    (void)waitAll;
    (void)milliseconds;
    for (uint32_t index = 0; index < count; ++index)
        pthread_join(threads[index], NULL);
}
#endif  // #ifdef _WIN32

#define TSNC_INVALID_INDEX 0xFFFFFFFF

typedef struct Job
{
    TsncJobFunction function;
    void*           context;
    uint32_t        nextIndex;
    uint32_t        remaining;
} Job;

typedef struct JobQueue
{
    Job*     jobs;
    uint32_t capacity;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
} JobQueue;

struct TsncJobSystem
{
    HANDLE*  workers;
    uint32_t workerCount;

    JobQueue queue;

    CRITICAL_SECTION   lock;
    CONDITION_VARIABLE cond;
    CONDITION_VARIABLE idleCond;

    uint32_t activeJobs;
    int32_t  stop;
};

static int32_t push(JobQueue* queue, const Job* job)
{
    if (queue->count >= queue->capacity)
        return 0;

    queue->jobs[queue->tail] = *job;
    queue->tail              = (queue->tail + 1) % queue->capacity;
    queue->count++;
    return 1;
}

static int32_t popJob(JobQueue* queue, Job* outJob)
{
    if (queue->count == 0)
        return 0;

    Job* job = &queue->jobs[queue->head];

    /* Emit a single instance */
    *outJob           = *job;
    outJob->nextIndex = job->nextIndex;

    /* Advance job state in-place */
    job->nextIndex++;
    job->remaining--;

    /* Only remove when fully consumed */
    if (job->remaining == 0)
    {
        queue->head = (queue->head + 1) % queue->capacity;
        queue->count--;
    }

    return 1;
}

typedef struct WorkerThreadParameters
{
    TsncJobSystem* system;
    uint32_t       threadId;
} WorkerThreadParameters;

static DWORD WINAPI workerThread(LPVOID arg)
{
    WorkerThreadParameters* param    = (WorkerThreadParameters*)arg;
    TsncJobSystem*          system   = param->system;
    uint32_t                threadId = param->threadId;

    free(param);

    while (1)
    {
        EnterCriticalSection(&system->lock);

        while (system->queue.count == 0 && !system->stop)
        {
            SleepConditionVariableCS(&system->cond, &system->lock, INFINITE);
        }

        if (system->stop)
        {
            LeaveCriticalSection(&system->lock);
            break;
        }

        Job job;
        int hasJob = popJob(&system->queue, &job);

        if (hasJob)
        {
            system->activeJobs++;
        }

        LeaveCriticalSection(&system->lock);

        if (hasJob)
        {
            job.function(job.context, job.nextIndex, threadId);

            EnterCriticalSection(&system->lock);

            system->activeJobs--;

            if (system->activeJobs == 0 && system->queue.count == 0)
            {
                WakeConditionVariable(&system->idleCond);
            }

            LeaveCriticalSection(&system->lock);
        }
    }

    return 0;
}

TsncJobSystem* tsncJobSystemCreate(const TsncJobSystemConfig* config)
{
    TsncJobSystem* system = (TsncJobSystem*)malloc(sizeof(TsncJobSystem));
    if (!system)
        return NULL;

    memset(system, 0, sizeof(TsncJobSystem));

    system->workerCount = config->workerCount;

    system->workers = (HANDLE*)malloc(sizeof(HANDLE) * system->workerCount);

    system->queue.capacity = config->maxJobs;
    system->queue.jobs     = (Job*)malloc(sizeof(Job) * system->queue.capacity);

    InitializeCriticalSection(&system->lock);
    InitializeConditionVariable(&system->cond);
    InitializeConditionVariable(&system->idleCond);

    for (uint32_t currentWorkerIndex = 0; currentWorkerIndex < system->workerCount; currentWorkerIndex++)
    {
        WorkerThreadParameters* param = (WorkerThreadParameters*)malloc(sizeof(WorkerThreadParameters));
        param->system                 = system;
        param->threadId               = currentWorkerIndex;

        system->workers[currentWorkerIndex] = CreateThread(NULL, 0, workerThread, param, 0, NULL);
    }

    return system;
}

void tsncJobSystemDestroy(TsncJobSystem* system)
{
    EnterCriticalSection(&system->lock);
    system->stop = 1;
    WakeAllConditionVariable(&system->cond);
    LeaveCriticalSection(&system->lock);

    WaitForMultipleObjects(system->workerCount, system->workers, TRUE, INFINITE);

    for (uint32_t currentWorkerIndex = 0; currentWorkerIndex < system->workerCount; currentWorkerIndex++)
    {
        CloseHandle(system->workers[currentWorkerIndex]);
    }

    DeleteCriticalSection(&system->lock);

    free(system->queue.jobs);
    free(system->workers);
    free(system);
}

void tsncAddJob(TsncJobSystem* system, TsncJobFunction function, void* context)
{
    Job job;
    job.function  = function;
    job.context   = context;
    job.nextIndex = 0;
    job.remaining = 1;

    EnterCriticalSection(&system->lock);
    push(&system->queue, &job);
    WakeConditionVariable(&system->cond);
    LeaveCriticalSection(&system->lock);
}

void tsncAddJobMany(TsncJobSystem* system, TsncJobFunction function, void* context, uint32_t jobCount)
{
    if (jobCount == 0)
        return;

    Job job;
    job.function  = function;
    job.context   = context;
    job.nextIndex = 0;
    job.remaining = jobCount;

    EnterCriticalSection(&system->lock);
    push(&system->queue, &job);
    WakeAllConditionVariable(&system->cond);
    LeaveCriticalSection(&system->lock);
}

void tsncWaitAll(TsncJobSystem* system)
{
    EnterCriticalSection(&system->lock);

    while (system->queue.count > 0 || system->activeJobs > 0)
    {
        SleepConditionVariableCS(&system->idleCond, &system->lock, INFINITE);
    }

    LeaveCriticalSection(&system->lock);
}
