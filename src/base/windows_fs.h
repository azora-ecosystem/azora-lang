#pragma once
#ifdef _WIN32
#include <windows.h>
#undef IN
#undef OUT
#undef ERROR
#include <direct.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <io.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include <algorithm>
#ifndef S_IFLNK
#define S_IFLNK 0120000
#endif
inline int lstat(const char *path,struct stat *info) {
    auto attr=GetFileAttributesA(path);
    if(attr!=INVALID_FILE_ATTRIBUTES && (attr&FILE_ATTRIBUTE_REPARSE_POINT)) {
        *info={};
        info->st_mode=S_IFLNK;
        return 0;
    }
    return ::stat(path,info);
}
inline int mkdir(const char *path,int) { return _mkdir(path); }
inline int setenv(const char *name,const char *value,int replace) {
    return !replace && getenv(name)?0:_putenv_s(name,value);
}
inline char *realpath(const char *path,char *output) {
    if(_access(path,0)) return nullptr;
    auto result=_fullpath(output,path,PATH_MAX);
    if(result) std::replace(result,result+strlen(result),'\\','/');
    return result;
}
inline char *mkdtemp(char *pattern) {
    return _mktemp_s(pattern,strlen(pattern)+1)==0 && !_mkdir(pattern)?pattern:nullptr;
}
inline int mkstemp(char *pattern) {
    if(_mktemp_s(pattern,strlen(pattern)+1)) return -1;
    return _open(pattern,_O_BINARY|_O_WRONLY|_O_CREAT|_O_EXCL,_S_IREAD|_S_IWRITE);
}
#endif
