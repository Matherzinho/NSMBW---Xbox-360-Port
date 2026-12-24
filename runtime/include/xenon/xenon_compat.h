#pragma once
// Incluído antes de cada arquivo do runtime no Xbox 360 (-include). Supre o que no PC vinha
// por tabela do windows.h ou dos cabeçalhos POSIX que o xsdk não tem.
#if defined(__cplusplus)
#include <dolphin/types.h>
#include <dolphin/gx/GXExtra.h>
#endif

#ifndef POLLIN
#define POLLIN 0x001
#define POLLPRI 0x002
#define POLLOUT 0x004
#define POLLERR 0x008
#define POLLHUP 0x010
#define POLLNVAL 0x020
#endif
#ifndef POLLRDNORM
#define POLLRDNORM 0x040
#define POLLRDBAND 0x080
#define POLLWRNORM 0x100
#define POLLWRBAND 0x200
#endif
