#pragma once
#include <io.h>
#include <direct.h>
#include <sys/stat.h>
typedef int ssize_t;
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#define mkdir(p,m) _mkdir(p)
#define fsync _commit
#define write _write
#define close _close
#define unlink _unlink
/* 二进制写，对应设备 VFS 的原始字节。 */
#define open(p,f,m) _open(p,(f)|_O_BINARY,_S_IREAD|_S_IWRITE)
