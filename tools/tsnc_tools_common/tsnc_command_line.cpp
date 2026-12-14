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

#include "tsnc_command_line.h"

#include <ctype.h>
#include <host/tsnc_shared/tsnc_error.h>
#include <host/tsnc_shared/tsnc_types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static bool isLongCommand(const char* arg)
{
    return arg[0] == '-' && arg[1] == '-';
}

static bool isShortCommand(const char* arg)
{
    return arg[0] == '-' && arg[1] != '-';
}

static const TsncCommandLineDefinition* findCommand(const char* token, const TsncCommandLineDefinition* commands, int commandCount, bool* isShort)
{
    if (isLongCommand(token))
    {
        const char* name = token + 2;
        for (int32_t currentCommandIndex = 0; currentCommandIndex < commandCount; ++currentCommandIndex)
        {
            if (strcmp(commands[currentCommandIndex].longName, name) == 0)
            {
                if (isShort)
                    *isShort = false;
                return &commands[currentCommandIndex];
            }
        }
    }
    else if (isShortCommand(token))
    {
        const char* name = token + 1;
        for (int32_t currentCommandIndex = 0; currentCommandIndex < commandCount; ++currentCommandIndex)
        {
            if (commands[currentCommandIndex].shortName && strcmp(commands[currentCommandIndex].shortName, name) == 0)
            {
                if (isShort)
                    *isShort = true;
                return &commands[currentCommandIndex];
            }
        }
    }

    return NULL;
}

static bool commandDefinitionsAreUnique(const TsncCommandLineDefinition* commands, int32_t commandCount)
{
    for (int32_t commandIndex = 0; commandIndex < commandCount; ++commandIndex)
    {
        for (int32_t otherCommandIndex = commandIndex + 1; otherCommandIndex < commandCount; ++otherCommandIndex)
        {
            const bool duplicateLongName  = strcmp(commands[commandIndex].longName, commands[otherCommandIndex].longName) == 0;
            const bool duplicateShortName = commands[commandIndex].shortName && commands[otherCommandIndex].shortName &&
                                            strcmp(commands[commandIndex].shortName, commands[otherCommandIndex].shortName) == 0;
            if (duplicateLongName || duplicateShortName)
            {
                return false;
            }
        }
    }

    return true;
}

static bool parseInteger(const char* text, int32_t* outValue)
{
    char*   end;
    int64_t v = strtol(text, &end, 10);
    if (*end != '\0')
    {
        return false;
    }
    *outValue = (int32_t)v;
    return true;
}

static bool parseFloat(const char* text, float* outValue)
{
    char* end;
    float v = strtof(text, &end);

    if (*end != '\0')
    {
        return false;
    }

    *outValue = v;
    return true;
}

static bool parseArgument(TsncArgument* outArg, TsncArgumentType type, const char* text)
{
    outArg->type = type;

    switch (type)
    {
    case TSNC_ARG_STRING:
        outArg->value.stringValue = text;
        return true;

    case TSNC_ARG_PATH:
        if (text[0] == '\0' || text[0] == '-')
        {
            return false;
        }
        outArg->value.pathValue = text;
        return true;

    case TSNC_ARG_INT:
        return parseInteger(text, &outArg->value.intValue);

    case TSNC_ARG_FLOAT:
        return parseFloat(text, &outArg->value.floatValue);

    case TSNC_ARG_BOOL:
        outArg->value.boolValue = true;
        return true;
    }

    return false;
}

TsncReturnCode tsncCommandLineParse(int32_t argc, const char** argv, const TsncCommandLineDefinition* commands, int32_t commandCount, void* userContext)
{
    int32_t usedOnce[64] = {0};

    if (commandCount > 64)
    {
        return TSNC_ERROR_TOO_MANY_ARGUMENTS;
    }

    if (!commandDefinitionsAreUnique(commands, commandCount))
    {
        return TSNC_ERROR_DUPLICATE_COMMAND;
    }

    for (int32_t currentArgumentIndex = 0; currentArgumentIndex < commandCount; ++currentArgumentIndex)
    {
        usedOnce[currentArgumentIndex] = 0;
    }

    for (int32_t currentArgumentIndex = 0; currentArgumentIndex < argc;)
    {
        const TsncCommandLineDefinition* currentCommandDefinition = findCommand(argv[currentArgumentIndex], commands, commandCount, NULL);
        TSNC_RETURN_ON_ERROR(currentCommandDefinition, TSNC_ERROR_UNKNOWN_COMMAND);

        const int32_t currentCommandIndex = (int32_t)(currentCommandDefinition - commands);

        if (currentCommandDefinition->multiplicity == TSNC_COMMAND_LINE_ONCE && usedOnce[currentCommandIndex])
        {
            return TSNC_ERROR_DUPLICATE_COMMAND;
        }

        const int32_t remainingArgumentCount = argc - currentArgumentIndex - 1;
        if (currentCommandDefinition->argumentCount > remainingArgumentCount)
        {
            return TSNC_ERROR_MISSING_ARGUMENT;
        }

        TsncArgument args[8];

        if (currentCommandDefinition->argumentCount > 8)
        {
            return TSNC_ERROR_TOO_MANY_ARGUMENTS;
        }

        for (int32_t currentParameterIndex = 0; currentParameterIndex < currentCommandDefinition->argumentCount; ++currentParameterIndex)
        {
            if (!parseArgument(&args[currentParameterIndex], currentCommandDefinition->argumentSpecs[currentParameterIndex].type, argv[currentArgumentIndex + 1 + currentParameterIndex]))
            {
                return TSNC_ERROR_INVALID_ARGUMENT;
            }
        }

        if (currentCommandDefinition->callback(userContext, currentCommandDefinition->argumentCount, args) != TSNC_OK)
        {
            return TSNC_ERROR_CALLBACK_ERROR;
        }

        usedOnce[currentCommandIndex] = 1;
        currentArgumentIndex += 1 + currentCommandDefinition->argumentCount;
    }

    return TSNC_OK;
}

void tsncCommandLinePrintUsage(const char* programName, const TsncCommandLineDefinition* commands, int32_t commandCount)
{
    printf("Usage:\n");
    printf("  %s <input> [commands]\n\n", programName);
    printf("Commands:\n");

    for (int32_t currentCommandIndex = 0; currentCommandIndex < commandCount; ++currentCommandIndex)
    {
        const TsncCommandLineDefinition* cmd = &commands[currentCommandIndex];

        if (cmd->shortName)
            printf("  -%s, --%s", cmd->shortName, cmd->longName);
        else
            printf("  --%s", cmd->longName);

        for (int32_t a = 0; a < cmd->argumentCount; ++a)
        {
            printf(" <%s>", cmd->argumentSpecs[a].name);
        }

        if (cmd->multiplicity == TSNC_COMMAND_LINE_REPEATABLE)
        {
            printf(" (repeatable)");
        }

        printf("\n      %s\n", cmd->help);
    }
}

const char* tsncCommandLineParseResultToString(TsncReturnCode result)
{
    switch (result)
    {
    case TSNC_OK:
        return "OK";
    case (TsncReturnCode)TSNC_ERROR_UNKNOWN_COMMAND:
        return "Unknown command";
    case (TsncReturnCode)TSNC_ERROR_INVALID_ARGUMENT:
        return "Invalid argument";
    case (TsncReturnCode)TSNC_ERROR_MISSING_ARGUMENT:
        return "Missing argument";
    case (TsncReturnCode)TSNC_ERROR_TOO_MANY_ARGUMENTS:
        return "Too many arguments";
    case (TsncReturnCode)TSNC_ERROR_DUPLICATE_COMMAND:
        return "Duplicate command";
    case (TsncReturnCode)TSNC_ERROR_CALLBACK_ERROR:
        return "Command rejected by callback";
    }

    return "Unknown error";
}

void tsncCommandLineCheckOutputCollision(TsncOutputCollisionCheck* check, const char* outputPath)
{
    if (!check || check->forceOverwrite || !outputPath)
        return;

    struct stat pathInfo;
    if (stat(outputPath, &pathInfo) != 0)
        return;

    if (check->collisionCount == 0)
        printf("The following output files already exist:\n");
    printf("  %s\n", outputPath);
    check->collisionCount++;
}

TsncReturnCode tsncCommandLineConfirmOverwrite(const TsncOutputCollisionCheck* check)
{
    TSNC_RETURN_ON_ERROR(check, TSNC_ERROR_NULL_POINTER);
    if (check->forceOverwrite || check->collisionCount == 0)
        return TSNC_OK;

    printf("Overwrite existing output file(s)? [Y/N] ");
    fflush(stdout);

    char response[16];
    if (!fgets(response, sizeof(response), stdin))
    {
        printf("\nOutput cancelled.\n");
        return TSNC_ERROR_IO;
    }

    char* begin = response;
    while (isspace((unsigned char)*begin))
        ++begin;

    char* end = begin + strlen(begin);
    while (end > begin && isspace((unsigned char)end[-1]))
        --end;
    *end = '\0';

    const bool confirmed = (tolower((unsigned char)begin[0]) == 'y' && begin[1] == '\0') ||
                           (tolower((unsigned char)begin[0]) == 'y' && tolower((unsigned char)begin[1]) == 'e' && tolower((unsigned char)begin[2]) == 's' && begin[3] == '\0');
    if (!confirmed)
    {
        printf("Output cancelled.\n");
        return TSNC_ERROR_IO;
    }

    return TSNC_OK;
}

TsncReturnCode tsncCommandLineConfirmOutputFileOverwrite(const char* outputPath, bool* overwriteAll, bool* outShouldWrite)
{
    TSNC_RETURN_ON_ERROR(outputPath, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(overwriteAll, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outShouldWrite, TSNC_ERROR_NULL_POINTER);

    *outShouldWrite = true;
    if (*overwriteAll)
        return TSNC_OK;

    struct stat pathInfo;
    if (stat(outputPath, &pathInfo) != 0)
        return TSNC_OK;

    while (true)
    {
        fprintf(stderr, "Output file already exists:\n  %s\nOverwrite? [Y]es / [N]o / Yes to [A]ll: ", outputPath);
        fflush(stderr);

        char response[16];
        if (!fgets(response, sizeof(response), stdin))
        {
            fprintf(stderr, "\nOutput cancelled.\n");
            return TSNC_ERROR_IO;
        }

        char* begin = response;
        while (*begin && isspace((unsigned char)*begin))
            ++begin;

        char* end = begin + strlen(begin);
        while (end > begin && isspace((unsigned char)end[-1]))
            *--end = '\0';

        if ((tolower((unsigned char)begin[0]) == 'y' && begin[1] == '\0') || _stricmp(begin, "yes") == 0)
            return TSNC_OK;

        if ((tolower((unsigned char)begin[0]) == 'n' && begin[1] == '\0') || _stricmp(begin, "no") == 0)
        {
            *outShouldWrite = false;
            return TSNC_OK;
        }

        if ((tolower((unsigned char)begin[0]) == 'a' && begin[1] == '\0') || _stricmp(begin, "all") == 0 || _stricmp(begin, "yes to all") == 0)
        {
            *overwriteAll = true;
            return TSNC_OK;
        }

        fprintf(stderr, "Please enter Y, N, or A.\n");
    }
}
