#include "../fakekernel.h"
/* the kernel's sys/fcntl.h: the host's, and what only a kernel's has */
#ifndef FAKEKERNEL_SYS_FCNTL_H
#define FAKEKERNEL_SYS_FCNTL_H
#include_next <sys/fcntl.h>
#define FREAD                           0x0001
#define FWRITE                          0x0002
#ifndef O_NOFOLLOW
#define O_NOFOLLOW                      0x20000
#endif
#endif
