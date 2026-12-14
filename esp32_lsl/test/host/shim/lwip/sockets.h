// SPDX-License-Identifier: MIT
// Host shim: lwIP's BSD socket API is the POSIX one.
#pragma once
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
