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

// POSIX (Linux / macOS) implementation of tsnc_cli_logger.h.
//
// When stderr is a terminal, tasks are drawn with a spinner / progress bar using ANSI escape
// sequences. When it is not (pipes, log files, Google Colab cells, nohup on a VPS), output falls
// back to plain "[ok] label  detail" lines, matching the non-console path of the Win32 logger.

#include "tsnc_cli_logger.h"

#include "tsnc_timer.h"

#include <host/tsnc_shared/tsnc_error.h>
#include <host/tsnc_shared/tsnc_util.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define TSNC_CLI_LOGGER_TEXT_CAPACITY        (512)
#define TSNC_CLI_LOGGER_LINE_CAPACITY        (2048)
#define TSNC_CLI_LOGGER_SPINNER_INTERVAL_MS  (80)
#define TSNC_CLI_LOGGER_HEADER_MINIMUM_WIDTH (80)

#define ANSI_RESET        "\x1b[0m"
#define ANSI_MIDDLE_BLUE  "\x1b[38;2;0;152;217m"
#define ANSI_WARNING      "\x1b[38;2;255;165;0m"
#define ANSI_ERROR        "\x1b[91m"
#define ANSI_GREEN        "\x1b[92m"
#define ANSI_RED          "\x1b[91m"
#define ANSI_BLUE         "\x1b[94m"
#define ANSI_GREY         "\x1b[37m"
#define ANSI_CLEAR_LINE   "\x1b[2K"
#define ANSI_HIDE_CURSOR  "\x1b[?25l"
#define ANSI_SHOW_CURSOR  "\x1b[?25h"

typedef enum TsncCliChecklistItemState
{
    TSNC_CLI_CHECKLIST_ITEM_PENDING,
    TSNC_CLI_CHECKLIST_ITEM_ACTIVE,
    TSNC_CLI_CHECKLIST_ITEM_COMPLETE,
    TSNC_CLI_CHECKLIST_ITEM_FAILED
} TsncCliChecklistItemState;

typedef struct TsncCliChecklistItem
{
    char*                     label;
    char                      detail[TSNC_CLI_LOGGER_TEXT_CAPACITY];
    TsncCliChecklistItemState state;
} TsncCliChecklistItem;

struct TsncCliLogger
{
    pthread_mutex_t lock;
    pthread_cond_t  wake;
    pthread_t       workerThread;
    bool            workerStarted;

    bool stderrIsConsole;
    bool stdoutIsConsole;
    bool cursorHidden;
    bool silent;
    bool stopping;
    bool taskActive;

    TsncCliTaskMode taskMode;
    char            taskLabel[TSNC_CLI_LOGGER_TEXT_CAPACITY];
    char            taskDetail[TSNC_CLI_LOGGER_TEXT_CAPACITY];
    uint32_t        spinnerFrame;
    uint32_t        completedSteps;
    uint32_t        totalSteps;
    uint32_t        previousCompletedSteps;
    TsncTimer       progressTimer;
    double          nanosecondsPerStep;
    bool            hasProgressRate;
    uint64_t        displayedEtaNanoseconds;
    bool            lineRendered;

    TsncCliChecklistItem* checklistItems;
    uint32_t              checklistItemCount;
    uint32_t              checklistItemAddCount;
    uint32_t              activeChecklistItemIndex;
    bool                  checklistItemActive;
    // Number of terminal lines written since the first checklist item was printed. Used to
    // move the cursor back up to redraw an item in place.
    uint32_t checklistLinesBelowFirstItem;
};

// Braille spinner frames (UTF-8).
static const char* const s_spinnerFrames[] = {"\xe2\xa0\x8b", "\xe2\xa0\x99", "\xe2\xa0\xb9", "\xe2\xa0\xb8", "\xe2\xa0\xbc",
                                              "\xe2\xa0\xb4", "\xe2\xa0\xa6", "\xe2\xa0\xa7", "\xe2\xa0\x87", "\xe2\xa0\x8f"};
static const char        s_checkMark[]     = "\xe2\x9c\x93";  // U+2713
static const char        s_crossMark[]     = "\xe2\x9c\x97";  // U+2717
static const char        s_pendingMark[]   = "\xe2\x97\x8b";  // U+25CB
static const char        s_barFilled[]     = "\xe2\x96\x88";  // U+2588
static const char        s_barEmpty[]      = "\xe2\x96\x91";  // U+2591

static volatile sig_atomic_t s_cursorHiddenGlobally = 0;

static void restoreCursorOnSignal(int signalNumber)
{
    if (s_cursorHiddenGlobally)
    {
        const ssize_t ignored = write(STDERR_FILENO, ANSI_SHOW_CURSOR, sizeof(ANSI_SHOW_CURSOR) - 1);
        (void)ignored;
    }
    signal(signalNumber, SIG_DFL);
    raise(signalNumber);
}

static void formatText(char* buffer, size_t bufferSize, const char* format, va_list arguments)
{
    if (!buffer || bufferSize == 0)
        return;

    buffer[0] = '\0';
    if (!format)
        return;

    vsnprintf(buffer, bufferSize, format, arguments);
    buffer[bufferSize - 1] = '\0';
}

static void copyText(char* destination, size_t destinationSize, const char* source)
{
    if (!destination || destinationSize == 0)
        return;

    if (!source)
    {
        destination[0] = '\0';
        return;
    }

    strncpy(destination, source, destinationSize - 1);
    destination[destinationSize - 1] = '\0';
}

static void appendText(char* destination, size_t capacity, size_t* length, const char* source)
{
    if (!destination || !length || !source || *length >= capacity - 1)
        return;

    while (*source && *length < capacity - 1)
        destination[(*length)++] = *source++;
    destination[*length] = '\0';
}

static uint32_t getConsoleWidth(void)
{
    struct winsize size;
    if (ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0)
        return size.ws_col;
    return 80;
}

// Counts UTF-8 code points (approximates terminal columns for the characters we emit).
static uint32_t visibleLength(const char* text)
{
    uint32_t count = 0;
    for (const unsigned char* c = (const unsigned char*)text; *c; ++c)
    {
        if ((*c & 0xc0) != 0x80)
            count++;
    }
    return count;
}

// Truncates a UTF-8 string so that it occupies at most maximumColumns code points.
static void truncateVisible(char* text, uint32_t maximumColumns)
{
    uint32_t count = 0;
    for (unsigned char* c = (unsigned char*)text; *c; ++c)
    {
        if ((*c & 0xc0) != 0x80)
        {
            if (count == maximumColumns)
            {
                *c = '\0';
                return;
            }
            count++;
        }
    }
}

static void writeStderr(const char* text)
{
    fputs(text, stderr);
}

static void updateCursorVisibilityLocked(TsncCliLogger* logger)
{
    if (!logger->stderrIsConsole)
        return;

    const bool shouldHideCursor = !logger->silent && (logger->taskActive || logger->checklistItemActive);
    if (shouldHideCursor == logger->cursorHidden)
        return;

    writeStderr(shouldHideCursor ? ANSI_HIDE_CURSOR : ANSI_SHOW_CURSOR);
    fflush(stderr);
    logger->cursorHidden    = shouldHideCursor;
    s_cursorHiddenGlobally  = shouldHideCursor ? 1 : 0;
}

static void formatEta(uint64_t nanoseconds, char* buffer, size_t bufferCapacity)
{
    const uint64_t totalSeconds = (nanoseconds + 999999999ull) / 1000000000ull;
    const uint64_t hours        = totalSeconds / 3600ull;
    const uint64_t minutes      = (totalSeconds / 60ull) % 60ull;
    const uint64_t seconds      = totalSeconds % 60ull;

    if (hours > 0)
        snprintf(buffer, bufferCapacity, "%llu:%02llu:%02llu", (unsigned long long)hours, (unsigned long long)minutes, (unsigned long long)seconds);
    else
        snprintf(buffer, bufferCapacity, "%02llu:%02llu", (unsigned long long)minutes, (unsigned long long)seconds);
}

static uint64_t selectDisplayedEta(uint64_t displayedNanoseconds, uint64_t candidateNanoseconds)
{
    if (displayedNanoseconds == 0 || candidateNanoseconds <= displayedNanoseconds)
        return candidateNanoseconds;

    const uint64_t increase = candidateNanoseconds - displayedNanoseconds;
    return increase > displayedNanoseconds / 10 ? candidateNanoseconds : displayedNanoseconds;
}

static void buildActiveLine(TsncCliLogger* logger, char* line, size_t lineCapacity)
{
    size_t length = 0;
    line[0]       = '\0';
    appendText(line, lineCapacity, &length, s_spinnerFrames[logger->spinnerFrame % TSNC_ARRAY_ELEMENT_COUNT(s_spinnerFrames)]);
    appendText(line, lineCapacity, &length, "  ");
    appendText(line, lineCapacity, &length, logger->taskLabel);

    const uint32_t consoleWidth = getConsoleWidth();

    if (logger->taskMode == TSNC_CLI_TASK_MODE_PROGRESS)
    {
        const uint32_t percentage  = logger->totalSteps > 0 ? (uint32_t)(((uint64_t)logger->completedSteps * 100ull) / logger->totalSteps) : 100;
        char           suffix[128] = {};
        if (logger->hasProgressRate && logger->completedSteps < logger->totalSteps)
        {
            char eta[32] = {};
            formatEta(logger->displayedEtaNanoseconds, eta, sizeof(eta));
            snprintf(suffix, sizeof(suffix), " %3u%%  %u/%u  ETA %s", percentage, logger->completedSteps, logger->totalSteps, eta);
        }
        else
        {
            snprintf(suffix, sizeof(suffix), " %3u%%  %u/%u  ETA --:--", percentage, logger->completedSteps, logger->totalSteps);
        }

        const uint32_t prefixLength = visibleLength(line);
        const uint32_t suffixLength = visibleLength(suffix);
        uint32_t       barWidth     = 0;
        if (consoleWidth > prefixLength + suffixLength + 5)
            barWidth = consoleWidth - prefixLength - suffixLength - 5;
        barWidth = TSNC_MIN(barWidth, 40u);

        if (barWidth >= 12)
        {
            appendText(line, lineCapacity, &length, "  [");
            const uint32_t filledCount = logger->totalSteps > 0 ? (uint32_t)(((uint64_t)barWidth * logger->completedSteps) / logger->totalSteps) : barWidth;
            for (uint32_t barIndex = 0; barIndex < barWidth; ++barIndex)
                appendText(line, lineCapacity, &length, barIndex < filledCount ? s_barFilled : s_barEmpty);
            appendText(line, lineCapacity, &length, "]");
        }
        appendText(line, lineCapacity, &length, suffix);
    }
    else if (logger->taskDetail[0] != '\0')
    {
        appendText(line, lineCapacity, &length, "  ");
        appendText(line, lineCapacity, &length, logger->taskDetail);
    }

    truncateVisible(line, consoleWidth > 1 ? consoleWidth - 1 : 1);
}

static void clearActiveLineLocked(TsncCliLogger* logger)
{
    if (!logger->stderrIsConsole || !logger->lineRendered)
        return;

    writeStderr("\r" ANSI_CLEAR_LINE);
    fflush(stderr);
    logger->lineRendered = false;
}

static void renderActiveLineLocked(TsncCliLogger* logger)
{
    if (!logger->stderrIsConsole || logger->silent || !logger->taskActive)
        return;

    char line[TSNC_CLI_LOGGER_LINE_CAPACITY];
    buildActiveLine(logger, line, sizeof(line));

    writeStderr("\r" ANSI_CLEAR_LINE ANSI_MIDDLE_BLUE);
    writeStderr(line);
    writeStderr(ANSI_RESET);
    fflush(stderr);
    logger->lineRendered = true;
}

static void freeChecklistLocked(TsncCliLogger* logger)
{
    if (!logger->checklistItems)
        return;

    for (uint32_t itemIndex = 0; itemIndex < logger->checklistItemCount; ++itemIndex)
        free(logger->checklistItems[itemIndex].label);

    free(logger->checklistItems);
    logger->checklistItems               = NULL;
    logger->checklistItemCount           = 0;
    logger->checklistItemAddCount        = 0;
    logger->checklistItemActive          = false;
    logger->activeChecklistItemIndex     = 0;
    logger->checklistLinesBelowFirstItem = 0;
}

static void writeChecklistItemText(TsncCliLogger* logger, const TsncCliChecklistItem* item)
{
    const char* marker;
    const char* markerColor;
    switch (item->state)
    {
    case TSNC_CLI_CHECKLIST_ITEM_ACTIVE:
        marker      = s_spinnerFrames[logger->spinnerFrame % TSNC_ARRAY_ELEMENT_COUNT(s_spinnerFrames)];
        markerColor = ANSI_BLUE;
        break;
    case TSNC_CLI_CHECKLIST_ITEM_COMPLETE:
        marker      = s_checkMark;
        markerColor = ANSI_GREEN;
        break;
    case TSNC_CLI_CHECKLIST_ITEM_FAILED:
        marker      = s_crossMark;
        markerColor = ANSI_RED;
        break;
    default:
        marker      = s_pendingMark;
        markerColor = ANSI_GREY;
        break;
    }

    char   text[TSNC_CLI_LOGGER_LINE_CAPACITY] = {};
    size_t length                              = 0;
    appendText(text, sizeof(text), &length, item->label);
    if (item->detail[0] != '\0')
    {
        appendText(text, sizeof(text), &length, "  ");
        appendText(text, sizeof(text), &length, item->detail);
    }

    const uint32_t consoleWidth = getConsoleWidth();
    truncateVisible(text, consoleWidth > 3 ? consoleWidth - 3 : 1);

    writeStderr("\r" ANSI_CLEAR_LINE);
    writeStderr(markerColor);
    writeStderr(marker);
    writeStderr(ANSI_RESET "  ");
    writeStderr(text);
}

// Redraws a checklist item in place by moving the cursor up to its line and back down again.
static void renderChecklistItemLocked(TsncCliLogger* logger, uint32_t itemIndex)
{
    if (!logger->stderrIsConsole || logger->silent || !logger->checklistItems || itemIndex >= logger->checklistItemAddCount)
        return;

    const uint32_t linesUp = logger->checklistLinesBelowFirstItem - itemIndex;
    if (linesUp > 0)
        fprintf(stderr, "\x1b[%uA", linesUp);

    writeChecklistItemText(logger, &logger->checklistItems[itemIndex]);

    if (linesUp > 0)
        fprintf(stderr, "\x1b[%uB", linesUp);
    writeStderr("\r");
    fflush(stderr);
}

static void writeTaskResultLocked(TsncCliLogger* logger, bool success, const char* detail)
{
    const bool shouldWrite = success ? !logger->silent : true;
    if (!shouldWrite)
        return;

    if (!logger->stderrIsConsole)
    {
        fprintf(stderr, "%s %s", success ? "[ok]" : "[failed]", logger->taskLabel);
        if (detail && detail[0] != '\0')
            fprintf(stderr, "  %s", detail);
        fputc('\n', stderr);
        fflush(stderr);
        return;
    }

    writeStderr(success ? ANSI_GREEN : ANSI_RED);
    writeStderr(success ? s_checkMark : s_crossMark);
    writeStderr(ANSI_RESET "  ");
    writeStderr(logger->taskLabel);
    if (detail && detail[0] != '\0')
    {
        writeStderr("  ");
        writeStderr(detail);
    }
    writeStderr("\n");
    fflush(stderr);
}

static void* loggerWorkerThread(void* context)
{
    TsncCliLogger* logger = (TsncCliLogger*)context;

    pthread_mutex_lock(&logger->lock);
    while (!logger->stopping)
    {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += (long)TSNC_CLI_LOGGER_SPINNER_INTERVAL_MS * 1000000L;
        if (deadline.tv_nsec >= 1000000000L)
        {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&logger->wake, &logger->lock, &deadline);

        if (logger->stopping)
            break;

        if (logger->taskActive && !logger->silent)
        {
            logger->spinnerFrame = (logger->spinnerFrame + 1) % TSNC_ARRAY_ELEMENT_COUNT(s_spinnerFrames);
            renderActiveLineLocked(logger);
        }
        else if (logger->checklistItemActive && !logger->silent)
        {
            logger->spinnerFrame = (logger->spinnerFrame + 1) % TSNC_ARRAY_ELEMENT_COUNT(s_spinnerFrames);
            renderChecklistItemLocked(logger, logger->activeChecklistItemIndex);
        }
    }
    pthread_mutex_unlock(&logger->lock);
    return NULL;
}

static void wakeWorker(TsncCliLogger* logger)
{
    pthread_mutex_lock(&logger->lock);
    pthread_cond_signal(&logger->wake);
    pthread_mutex_unlock(&logger->lock);
}

TsncCliLogger* tsncCliLoggerCreate(bool silent)
{
    TsncCliLogger* logger = (TsncCliLogger*)malloc(sizeof(TsncCliLogger));
    if (!logger)
        return NULL;
    memset(logger, 0, sizeof(TsncCliLogger));

    const char* term        = getenv("TERM");
    const bool  dumbTerm    = term && strcmp(term, "dumb") == 0;
    logger->silent          = silent;
    logger->stderrIsConsole = isatty(STDERR_FILENO) && !dumbTerm;
    logger->stdoutIsConsole = isatty(STDOUT_FILENO) && !dumbTerm;

    pthread_mutex_init(&logger->lock, NULL);
    pthread_cond_init(&logger->wake, NULL);

    if (logger->stderrIsConsole)
    {
        signal(SIGINT, restoreCursorOnSignal);
        signal(SIGTERM, restoreCursorOnSignal);

        if (pthread_create(&logger->workerThread, NULL, loggerWorkerThread, logger) == 0)
            logger->workerStarted = true;
        else
            logger->stderrIsConsole = false;
    }

    return logger;
}

void tsncCliLoggerDestroy(TsncCliLogger* logger)
{
    if (!logger)
        return;

    pthread_mutex_lock(&logger->lock);
    clearActiveLineLocked(logger);
    if (logger->checklistItemActive && logger->activeChecklistItemIndex < logger->checklistItemAddCount)
    {
        logger->checklistItems[logger->activeChecklistItemIndex].state = TSNC_CLI_CHECKLIST_ITEM_FAILED;
        renderChecklistItemLocked(logger, logger->activeChecklistItemIndex);
    }
    freeChecklistLocked(logger);
    logger->taskActive = false;
    logger->stopping   = true;
    updateCursorVisibilityLocked(logger);
    pthread_cond_signal(&logger->wake);
    pthread_mutex_unlock(&logger->lock);

    if (logger->workerStarted)
        pthread_join(logger->workerThread, NULL);

    if (logger->stderrIsConsole)
    {
        writeStderr(ANSI_RESET);
        fflush(stderr);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
    }

    pthread_cond_destroy(&logger->wake);
    pthread_mutex_destroy(&logger->lock);
    free(logger);
}

void tsncCliLoggerSetSilent(TsncCliLogger* logger, bool silent)
{
    if (!logger)
        return;

    pthread_mutex_lock(&logger->lock);
    if (silent)
        clearActiveLineLocked(logger);
    logger->silent = silent;
    updateCursorVisibilityLocked(logger);
    if (!logger->silent)
        renderActiveLineLocked(logger);
    pthread_mutex_unlock(&logger->lock);
}

bool tsncCliLoggerIsInteractive(const TsncCliLogger* logger)
{
    return logger ? logger->stderrIsConsole : false;
}

void tsncCliLoggerBeginTask(TsncCliLogger* logger, TsncCliTaskMode mode, const char* label)
{
    if (!logger)
        return;

    pthread_mutex_lock(&logger->lock);
    clearActiveLineLocked(logger);
    logger->taskMode                = mode;
    logger->taskActive              = true;
    logger->spinnerFrame            = 0;
    logger->completedSteps          = 0;
    logger->totalSteps              = 0;
    logger->previousCompletedSteps  = 0;
    logger->nanosecondsPerStep      = 0.0;
    logger->hasProgressRate         = false;
    logger->displayedEtaNanoseconds = 0;
    tsncTimerStart(&logger->progressTimer);
    copyText(logger->taskLabel, sizeof(logger->taskLabel), label);
    logger->taskDetail[0] = '\0';
    updateCursorVisibilityLocked(logger);
    renderActiveLineLocked(logger);
    pthread_mutex_unlock(&logger->lock);

    wakeWorker(logger);
}

void tsncCliLoggerUpdateTask(TsncCliLogger* logger, const char* detailFormat, ...)
{
    if (!logger)
        return;

    char    detail[TSNC_CLI_LOGGER_TEXT_CAPACITY] = {};
    va_list arguments;
    va_start(arguments, detailFormat);
    formatText(detail, sizeof(detail), detailFormat, arguments);
    va_end(arguments);

    pthread_mutex_lock(&logger->lock);
    copyText(logger->taskDetail, sizeof(logger->taskDetail), detail);
    renderActiveLineLocked(logger);
    pthread_mutex_unlock(&logger->lock);
}

void tsncCliLoggerUpdateProgress(TsncCliLogger* logger, uint32_t completedSteps, uint32_t totalSteps)
{
    if (!logger)
        return;

    pthread_mutex_lock(&logger->lock);
    if (completedSteps > logger->previousCompletedSteps)
    {
        const double elapsedNanoseconds = (double)tsncTimerStop(&logger->progressTimer);
        const double sampleRate         = elapsedNanoseconds / (double)(completedSteps - logger->previousCompletedSteps);
        logger->nanosecondsPerStep      = logger->hasProgressRate ? logger->nanosecondsPerStep * 0.75 + sampleRate * 0.25 : sampleRate;
        logger->hasProgressRate         = true;
        logger->previousCompletedSteps  = completedSteps;
        tsncTimerStart(&logger->progressTimer);
    }
    logger->completedSteps = TSNC_MIN(completedSteps, totalSteps);
    logger->totalSteps     = totalSteps;
    if (logger->hasProgressRate)
    {
        const uint64_t remainingSteps   = totalSteps - logger->completedSteps;
        const uint64_t candidateEta     = (uint64_t)(logger->nanosecondsPerStep * (double)remainingSteps);
        logger->displayedEtaNanoseconds = selectDisplayedEta(logger->displayedEtaNanoseconds, candidateEta);
    }
    renderActiveLineLocked(logger);
    pthread_mutex_unlock(&logger->lock);
}

static void finishTask(TsncCliLogger* logger, bool success, const char* detail)
{
    if (!logger)
    {
        if (!success && detail && detail[0] != '\0')
            fprintf(stderr, "[failed] %s\n", detail);
        return;
    }

    pthread_mutex_lock(&logger->lock);
    clearActiveLineLocked(logger);
    logger->taskActive = false;
    updateCursorVisibilityLocked(logger);
    writeTaskResultLocked(logger, success, detail);
    pthread_mutex_unlock(&logger->lock);
}

void tsncCliLoggerCompleteTask(TsncCliLogger* logger, const char* detailFormat, ...)
{
    char    detail[TSNC_CLI_LOGGER_TEXT_CAPACITY] = {};
    va_list arguments;
    va_start(arguments, detailFormat);
    formatText(detail, sizeof(detail), detailFormat, arguments);
    va_end(arguments);
    finishTask(logger, true, detail);
}

void tsncCliLoggerFailTask(TsncCliLogger* logger, const char* detailFormat, ...)
{
    char    detail[TSNC_CLI_LOGGER_TEXT_CAPACITY] = {};
    va_list arguments;
    va_start(arguments, detailFormat);
    formatText(detail, sizeof(detail), detailFormat, arguments);
    va_end(arguments);
    finishTask(logger, false, detail);
}

static uint32_t countNewlines(const char* text)
{
    uint32_t count = 0;
    for (; *text; ++text)
    {
        if (*text == '\n')
            count++;
    }
    return count;
}

static void writeFormatted(TsncCliLogger* logger, FILE* stream, bool streamIsConsole, const char* color, bool suppressWhenSilent, const char* format, va_list arguments)
{
    char text[TSNC_CLI_LOGGER_TEXT_CAPACITY] = {};
    formatText(text, sizeof(text), format, arguments);

    if (!logger)
    {
        fputs(text, stream);
        fflush(stream);
        return;
    }
    if (suppressWhenSilent && logger->silent)
        return;
    if (text[0] == '\0')
        return;

    pthread_mutex_lock(&logger->lock);
    const bool redrawTask = logger->taskActive && logger->stderrIsConsole && !logger->silent;
    if (redrawTask)
        clearActiveLineLocked(logger);

    if (streamIsConsole && color)
    {
        fputs(color, stream);
        fputs(text, stream);
        fputs(ANSI_RESET, stream);
    }
    else
    {
        fputs(text, stream);
    }
    fflush(stream);

    if (logger->checklistItems && logger->checklistItemAddCount > 0 && streamIsConsole)
        logger->checklistLinesBelowFirstItem += countNewlines(text);

    if (redrawTask)
        renderActiveLineLocked(logger);
    pthread_mutex_unlock(&logger->lock);
}

void tsncCliLoggerWriteStatus(TsncCliLogger* logger, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    writeFormatted(logger, stderr, logger ? logger->stderrIsConsole : false, NULL, true, format, arguments);
    va_end(arguments);
}

void tsncCliLoggerWriteWarning(TsncCliLogger* logger, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    writeFormatted(logger, stderr, logger ? logger->stderrIsConsole : false, ANSI_WARNING, true, format, arguments);
    va_end(arguments);
}

void tsncCliLoggerWriteError(TsncCliLogger* logger, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    writeFormatted(logger, stderr, logger ? logger->stderrIsConsole : false, ANSI_ERROR, false, format, arguments);
    va_end(arguments);
}

void tsncCliLoggerWriteOutput(TsncCliLogger* logger, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    writeFormatted(logger, stdout, logger ? logger->stdoutIsConsole : false, NULL, false, format, arguments);
    va_end(arguments);
}

void tsncCliLoggerWriteOutputFile(TsncCliLogger* logger, const char* path)
{
    if (!path)
        return;

    if (!logger)
    {
        fprintf(stdout, "    [ok] %s\n", path);
        fflush(stdout);
        return;
    }

    pthread_mutex_lock(&logger->lock);

    const bool redrawTask = logger->taskActive && logger->stderrIsConsole && !logger->silent;
    if (redrawTask)
        clearActiveLineLocked(logger);

    if (logger->stdoutIsConsole)
        fprintf(stdout, "    " ANSI_GREEN "%s" ANSI_RESET "  %s\n", s_checkMark, path);
    else
        fprintf(stdout, "    [ok] %s\n", path);
    fflush(stdout);

    if (redrawTask)
        renderActiveLineLocked(logger);

    pthread_mutex_unlock(&logger->lock);
}

static void writePlainHeader(const char* toolName)
{
    fprintf(stderr, "\nIntel(R) Texture Set Neural Compression\n\n%s\nCopyright (C) 2026 Intel Corporation. All rights reserved.\n\n", toolName);
    fflush(stderr);
}

void tsncCliLoggerWriteHeader(TsncCliLogger* logger, const char* toolName)
{
    if (!toolName)
        return;

    if (!logger)
    {
        writePlainHeader(toolName);
        return;
    }

    if (logger->silent)
        return;

    pthread_mutex_lock(&logger->lock);
    if (logger->stderrIsConsole && getConsoleWidth() >= TSNC_CLI_LOGGER_HEADER_MINIMUM_WIDTH)
    {
        fprintf(stderr,
                "\n\x1b[1mIntel(R) Texture Set Neural Compression" ANSI_RESET "\n\n" ANSI_MIDDLE_BLUE "%s" ANSI_RESET
                "\nCopyright (C) 2026 Intel Corporation. All rights reserved.\n\n",
                toolName);
        fflush(stderr);
    }
    else
    {
        writePlainHeader(toolName);
    }
    pthread_mutex_unlock(&logger->lock);
}

TsncReturnCode tsncCliLoggerBeginChecklist(TsncCliLogger* logger, const char* heading, uint32_t itemCount)
{
    if (!logger)
        return TSNC_OK;
    TSNC_RETURN_ON_ERROR(itemCount > 0, TSNC_ERROR_INVALID_ARGUMENT);

    pthread_mutex_lock(&logger->lock);
    freeChecklistLocked(logger);
    logger->checklistItems = (TsncCliChecklistItem*)malloc((size_t)itemCount * sizeof(TsncCliChecklistItem));
    if (!logger->checklistItems)
    {
        pthread_mutex_unlock(&logger->lock);
        return TSNC_ERROR_OUT_OF_MEMORY;
    }

    memset(logger->checklistItems, 0, (size_t)itemCount * sizeof(TsncCliChecklistItem));
    logger->checklistItemCount           = itemCount;
    logger->checklistLinesBelowFirstItem = 0;

    if (logger->stderrIsConsole && !logger->silent && heading)
    {
        fprintf(stderr, "%s\n", heading);
        fflush(stderr);
    }
    pthread_mutex_unlock(&logger->lock);
    return TSNC_OK;
}

TsncReturnCode tsncCliLoggerAddChecklistItem(TsncCliLogger* logger, uint32_t itemIndex, const char* label)
{
    if (!logger)
        return TSNC_OK;
    TSNC_RETURN_ON_ERROR(label, TSNC_ERROR_NULL_POINTER);

    pthread_mutex_lock(&logger->lock);
    if (!logger->checklistItems || itemIndex != logger->checklistItemAddCount || itemIndex >= logger->checklistItemCount)
    {
        pthread_mutex_unlock(&logger->lock);
        return TSNC_ERROR_INVALID_ARGUMENT;
    }

    TsncCliChecklistItem* item = &logger->checklistItems[itemIndex];
    const size_t          size = strlen(label) + 1;
    item->label                = (char*)malloc(size);
    if (!item->label)
    {
        pthread_mutex_unlock(&logger->lock);
        return TSNC_ERROR_OUT_OF_MEMORY;
    }
    memcpy(item->label, label, size);
    item->state = TSNC_CLI_CHECKLIST_ITEM_PENDING;
    logger->checklistItemAddCount++;

    if (logger->stderrIsConsole && !logger->silent)
    {
        // Items are printed on consecutive lines; the cursor is left at the start of the line
        // below the most recent item.
        writeChecklistItemText(logger, item);
        writeStderr("\n");
        fflush(stderr);
        logger->checklistLinesBelowFirstItem++;
    }

    pthread_mutex_unlock(&logger->lock);
    return TSNC_OK;
}

void tsncCliLoggerBeginChecklistItem(TsncCliLogger* logger, uint32_t itemIndex)
{
    if (!logger)
        return;

    pthread_mutex_lock(&logger->lock);
    if (logger->checklistItems && itemIndex < logger->checklistItemAddCount)
    {
        logger->checklistItems[itemIndex].state = TSNC_CLI_CHECKLIST_ITEM_ACTIVE;
        logger->activeChecklistItemIndex        = itemIndex;
        logger->checklistItemActive             = true;
        logger->spinnerFrame                    = 0;
        updateCursorVisibilityLocked(logger);
        renderChecklistItemLocked(logger, itemIndex);
    }
    pthread_cond_signal(&logger->wake);
    pthread_mutex_unlock(&logger->lock);
}

static void finishChecklistItem(TsncCliLogger* logger, uint32_t itemIndex, bool success, const char* detail)
{
    if (!logger)
        return;

    pthread_mutex_lock(&logger->lock);
    if (logger->checklistItems && itemIndex < logger->checklistItemAddCount)
    {
        TsncCliChecklistItem* item = &logger->checklistItems[itemIndex];
        copyText(item->detail, sizeof(item->detail), detail);
        item->state = success ? TSNC_CLI_CHECKLIST_ITEM_COMPLETE : TSNC_CLI_CHECKLIST_ITEM_FAILED;

        if (logger->stderrIsConsole && !logger->silent)
        {
            renderChecklistItemLocked(logger, itemIndex);
        }
        else if (logger->stderrIsConsole && !success)
        {
            writeChecklistItemText(logger, item);
            writeStderr("\n");
            fflush(stderr);
        }
        else if (!logger->silent || !success)
        {
            fprintf(stderr, "%s %s", success ? "[ok]" : "[failed]", item->label);
            if (item->detail[0] != '\0')
                fprintf(stderr, "  %s", item->detail);
            fputc('\n', stderr);
            fflush(stderr);
        }

        if (logger->checklistItemActive && logger->activeChecklistItemIndex == itemIndex)
        {
            logger->checklistItemActive = false;
            updateCursorVisibilityLocked(logger);
        }
    }
    pthread_mutex_unlock(&logger->lock);
}

void tsncCliLoggerCompleteChecklistItem(TsncCliLogger* logger, uint32_t itemIndex, const char* detailFormat, ...)
{
    char    detail[TSNC_CLI_LOGGER_TEXT_CAPACITY] = {};
    va_list arguments;
    va_start(arguments, detailFormat);
    formatText(detail, sizeof(detail), detailFormat, arguments);
    va_end(arguments);
    finishChecklistItem(logger, itemIndex, true, detail);
}

void tsncCliLoggerFailChecklistItem(TsncCliLogger* logger, uint32_t itemIndex, const char* detailFormat, ...)
{
    char    detail[TSNC_CLI_LOGGER_TEXT_CAPACITY] = {};
    va_list arguments;
    va_start(arguments, detailFormat);
    formatText(detail, sizeof(detail), detailFormat, arguments);
    va_end(arguments);
    finishChecklistItem(logger, itemIndex, false, detail);
}

void tsncCliLoggerEndChecklist(TsncCliLogger* logger)
{
    if (!logger)
        return;

    pthread_mutex_lock(&logger->lock);
    if (logger->stderrIsConsole && !logger->silent && logger->checklistItems)
    {
        writeStderr("\n");
        fflush(stderr);
    }
    freeChecklistLocked(logger);
    updateCursorVisibilityLocked(logger);
    pthread_mutex_unlock(&logger->lock);
}

uint64_t tsncCliLoggerEstimateRemainingNanoseconds(uint32_t completedSteps, uint32_t totalSteps, uint64_t elapsedNanoseconds)
{
    if (completedSteps == 0 || completedSteps >= totalSteps)
        return 0;

    const uint64_t remainingSteps = totalSteps - completedSteps;
    return (uint64_t)(((long double)elapsedNanoseconds * remainingSteps) / completedSteps);
}

void tsncCliLoggerFormatDuration(uint64_t durationNanoseconds, char* buffer, uint32_t bufferSize)
{
    if (!buffer || bufferSize == 0)
        return;

    const uint64_t totalMilliseconds = durationNanoseconds / 1000000ull;
    const uint64_t hours             = totalMilliseconds / 3600000ull;
    const uint64_t minutes           = (totalMilliseconds / 60000ull) % 60ull;
    const uint64_t seconds           = (totalMilliseconds / 1000ull) % 60ull;
    const uint64_t milliseconds      = totalMilliseconds % 1000ull;

    if (hours > 0)
        snprintf(buffer, bufferSize, "%llu:%02llu:%02llu.%03llu", (unsigned long long)hours, (unsigned long long)minutes, (unsigned long long)seconds, (unsigned long long)milliseconds);
    else if (minutes > 0)
        snprintf(buffer, bufferSize, "%llu:%02llu.%03llu", (unsigned long long)minutes, (unsigned long long)seconds, (unsigned long long)milliseconds);
    else
        snprintf(buffer, bufferSize, "%llu.%03llus", (unsigned long long)seconds, (unsigned long long)milliseconds);
    buffer[bufferSize - 1] = '\0';
}
