#include "base/windows_process.h"
namespace azora {
int runProcessIn(const std::string& directory,const std::vector<std::string>& command) {
    win::Handle child;
    child.value=win::launch(command,directory);
    DWORD code;
    if(WaitForSingleObject(child.value,INFINITE)!=WAIT_OBJECT_0 || !GetExitCodeProcess(child.value,&code))
        fail("cannot wait for process");
    return (int)code;
}
ProcessOutput captureProcess(const std::vector<std::string>& command,const std::optional<std::string>& directory,std::optional<int> seconds) {
    win::Handle reader,writer,child;
    win::pipe(reader,writer,true);
    child.value=win::launch(command,directory.value_or(""),nullptr,writer.value);
    writer.reset();
    ProcessOutput result;
    double start=nowSeconds();
    char bytes[65536];
    for(;;) {
        bool done=WaitForSingleObject(child.value,0)==WAIT_OBJECT_0;
        if(!done && seconds && nowSeconds()-start>=*seconds) {
            TerminateProcess(child.value,124);
            result.timedOut=true;
        }
        DWORD count=0;
        if(PeekNamedPipe(reader.value,nullptr,0,nullptr,&count,nullptr) && count &&
           ReadFile(reader.value,bytes,count>sizeof bytes?sizeof bytes:count,&count,nullptr) && count)
            result.output.append(bytes,count);
        else if(done) break;
        else Sleep(2);
    }
    DWORD code;
    if(!GetExitCodeProcess(child.value,&code)) fail("cannot get exit status");
    result.status=(int)code;
    result.output=encodeUtf8(decodeUtf8(result.output));
    return result;
}
}
