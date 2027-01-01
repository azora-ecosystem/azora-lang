#pragma once
#include "base/failure.h"
#include <windows.h>
#include <string>
#include <vector>
namespace azora::win {
struct Handle {
    HANDLE value=nullptr;
    ~Handle() { reset(); }
    void reset() { if(value && value!=INVALID_HANDLE_VALUE) CloseHandle(value); value=nullptr; }
    HANDLE take() {auto h=value; value=nullptr;return h;}
    Handle()=default;
    Handle(const Handle&)=delete;
};
inline std::string quote(const std::string& arg) {
    std::string result="\"";
    unsigned slashes=0;
    for(char ch:arg) {
        if(ch=='\\') {++slashes;continue;}
        result.append(ch=='"'?2*slashes+1:slashes,'\\');
        result+=ch;
        slashes=0;
    }
    return result.append(2*slashes,'\\')+"\"";
}
inline void pipe(Handle& reader,Handle& writer,bool inheritWriter) {
    SECURITY_ATTRIBUTES sa{sizeof sa,nullptr,TRUE};
    if(!CreatePipe(&reader.value,&writer.value,&sa,0) ||
       !SetHandleInformation(inheritWriter?reader.value:writer.value,HANDLE_FLAG_INHERIT,0))
        fail("cannot create Windows child pipe");
}
inline HANDLE launch(const std::vector<std::string>& command,const std::string& cwd,HANDLE input=nullptr,HANDLE output=nullptr) {
    if(command.empty()) fail("empty command");
    STARTUPINFOA si{};
    si.cb=sizeof si;
    if(input || output) {
        si.dwFlags=STARTF_USESTDHANDLES;
        si.hStdInput=input?input:GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput=output?output:GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError=output?output:GetStdHandle(STD_ERROR_HANDLE);
    }
    std::string line;
    for(auto& arg:command) {
        if(!line.empty()) line+=' ';
        line+=quote(arg);
    }
    PROCESS_INFORMATION pi{};
    if(!CreateProcessA(nullptr,line.data(),nullptr,nullptr,TRUE,0,nullptr,cwd.empty()?nullptr:cwd.c_str(),&si,&pi))
        fail("cannot start "+command.front()+" (Windows error "+std::to_string(GetLastError())+")");
    CloseHandle(pi.hThread);
    return pi.hProcess;
}
}
