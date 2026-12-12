#pragma once
// Journal de debug partagé entre receiver.cpp et les sorties d'affichage.
// `isDebugMode` est défini dans receiver.cpp (option --debug).
#include <iostream>

extern bool isDebugMode;

#define DEBUG_COUT      \
    if (isDebugMode)    \
    std::cout
