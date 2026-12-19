/*
 *   OpenTIMS: a fully open-source library for opening Bruker's TimsTOF data files.
 *   Copyright (C) 2020-2026 Michał Startek and Mateusz Łącki
 *
 *   Licensed under the MIT License. See LICENCE file in the project root for details.
 */

#pragma once

#if defined (__unix__) || (defined (__APPLE__) && defined (__MACH__))
    #define OPENTIMS_UNIX
    #include <unistd.h>
    #ifndef _POSIX_VERSION
        #warning "Seems we're on Unix but not POSIX. Things might break."
    #endif
#elif defined(_WIN32) || defined(_WIN64)
    #define OPENTIMS_WINDOWS
#endif

#if (defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)) && !defined(_M_ARM64EC)
    #define OPENTIMS_X86
#endif
