#include "crash_reporting.h"
#include "debug_log.h"
#include <objbase.h>
#include <boost/stacktrace.hpp>
#include <boost/stacktrace/this_thread.hpp>
#include <json.hpp>
#include <atomic>
#include <fstream>
#include <sstream>
#include <typeinfo>
#include <cstdlib>
#include <csignal>
#include <thread>
#include <intrin.h>
#include <deque>
#include <cstring>
#include <utility>
namespace reporting {
namespace {
using Json=nlohmann::json;
fs::path root,session;
std::atomic<bool> ready=false,reported=false;
bool dialogs=true;
HANDLE emergency=INVALID_HANDLE_VALUE;
HANDLE phaseFile=INVALID_HANDLE_VALUE,phaseMapping=nullptr;
char* phaseView=nullptr;
DWORD phaseOwner=0;
thread_local const char* operation="startup";
std::string buildIdentity,sessionIdentity;
std::mutex breadcrumbMutex;
std::deque<Json> breadcrumbs;
std::deque<Json> audioBreadcrumbs;
std::thread sessionCleanup;
std::jthread watchdog;
std::atomic<ULONGLONG> uiHeartbeat=0;
std::atomic<bool> audioStall=false;
ULONGLONG awakeMilliseconds() noexcept {
    ULONGLONG time=0;
    QueryUnbiasedInterruptTime(&time);
    return time/10000;
}
void pruneSessions(){
    std::vector<fs::directory_entry> completed;
    for(const auto& entry:fs::directory_iterator(root/"sessions")){
        if(!entry.is_directory()||entry.is_symlink()||entry.path()==session)continue;
        if(!fs::exists(entry.path()/"exit.json")){
            // Do not remove another live player's session. Crashed runs are
            // eligible too, once their native report has had time to arrive.
            if(fs::file_time_type::clock::now()-entry.last_write_time()<std::chrono::minutes(5))continue;
            const auto info=entry.path()/"session.json";
            std::ifstream input(info);Json identity;input>>identity;
            HANDLE process=OpenProcess(SYNCHRONIZE,FALSE,identity.at("pid").get<DWORD>());
            if(process){const bool active=WaitForSingleObject(process,0)==WAIT_TIMEOUT;CloseHandle(process);if(active)continue;}
        }
        completed.push_back(entry);
    }
    std::sort(completed.begin(),completed.end(),[](const auto& a,const auto& b){return a.last_write_time()>b.last_write_time();});
    for(size_t i=100;i<completed.size();++i)fs::remove_all(completed[i].path());
}
std::string uuid(){
    GUID id{};
    if(FAILED(CoCreateGuid(&id)))throw std::runtime_error("Cannot allocate report identity.");
    const auto* bytes=reinterpret_cast<const unsigned char*>(&id);
    constexpr char hex[]="0123456789abcdef";
    std::string result;
    result.reserve(sizeof(id)*2);
    for(size_t i=0;i<sizeof(id);++i){
        result.push_back(hex[bytes[i]>>4]);
        result.push_back(hex[bytes[i]&15]);
    }
    return result;
}
std::string read(const fs::path& p){std::ifstream in(p,std::ios::binary);return {std::istreambuf_iterator<char>(in),{}};}
void persist(const fs::path& p,const std::string& bytes){
    const auto file=CreateFileW(p.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr);
    if(file==INVALID_HANDLE_VALUE)throw std::runtime_error("Cannot create incident file (Windows "+std::to_string(GetLastError())+").");
    DWORD count=0;const bool success=WriteFile(file,bytes.data(),static_cast<DWORD>(bytes.size()),&count,nullptr)&&count==bytes.size()&&FlushFileBuffers(file);
    CloseHandle(file);if(!success)throw std::runtime_error("Cannot persist incident file.");
}
void warning(const char* message)noexcept{
    OutputDebugStringA(message);
    if(dialogs)MessageBoxA(nullptr,message,"Prappy: crash reporting unavailable",MB_OK|MB_ICONWARNING);
    else std::fprintf(stderr,"%s\n",message);
}
void emergencyWrite(const char* message,DWORD length)noexcept{
    if(emergency!=INVALID_HANDLE_VALUE){DWORD written=0;WriteFile(emergency,message,length,&written,nullptr);FlushFileBuffers(emergency);}
}
void terminateHandler()noexcept{
    static constexpr char message[]="std::terminate called.\r\n";
    emergencyWrite(message,sizeof(message)-1);
    RaiseException(0xE0425053,EXCEPTION_NONCONTINUABLE,0,nullptr);
    TerminateProcess(GetCurrentProcess(),3);std::abort();
}
Json metadata(){SYSTEMTIME t{};GetSystemTime(&t);char stamp[40]{};std::snprintf(stamp,sizeof(stamp),"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,t.wMilliseconds);
    return Json{{"utc",stamp},{"pid",GetCurrentProcessId()},{"tid",GetCurrentThreadId()},{"build_id",buildIdentity},{"session_id",sessionIdentity},{"operation",operation}};
}
void pruneIncidents(const fs::path& incidents,const fs::path& keep){
    std::vector<fs::directory_entry> entries;uintmax_t bytes=0;
    for(const auto& e:fs::directory_iterator(incidents))if(e.is_directory()&&!e.is_symlink()){
        if(e.path()!=keep){
            if(fs::file_time_type::clock::now()-e.last_write_time()<std::chrono::minutes(1))continue;
            entries.push_back(e);
        }
        for(const auto& file:fs::directory_iterator(e.path()))if(file.is_regular_file())bytes+=file.file_size();
    }
    std::sort(entries.begin(),entries.end(),[](const auto& a,const auto& b){return a.last_write_time()<b.last_write_time();});
    for(size_t i=0;i<entries.size()&&(entries.size()+1-i>50||bytes>1024ULL*1024*1024);++i){
        uintmax_t size=0;for(const auto& f:fs::directory_iterator(entries[i].path()))if(f.is_regular_file())size+=f.file_size();
        fs::remove_all(entries[i].path());bytes-=std::min(bytes,size);
    }
}
void saveEvent(const fs::path& folder,Json event){
    fs::create_directories(folder);
    {
        std::lock_guard lock(breadcrumbMutex);
        event["breadcrumbs"]=breadcrumbs;
        event["audio_breadcrumbs"]=audioBreadcrumbs;
    }
    for(const auto* name:{"session.json","player-build.json","emergency.txt","phase.txt"}){
        const auto source=session/name;
        if(fs::exists(source))fs::copy_file(source,folder/name,fs::copy_options::overwrite_existing);
    }
    persist(folder/"event.json",event.dump(2));
    try{pruneIncidents(folder.parent_path(),folder);}catch(...){/* keep the newly saved report */}
}
void captureStall(const fs::path& helper,const char* category,ULONGLONG uiAge){
    const auto id=uuid();
    const auto folder=root/"incidents"/id;
    fs::create_directories(folder);
    auto event=metadata();
    event["incident_id"]=id;
    event["category"]=category;
    event["ui_heartbeat_age_ms"]=uiAge;
    event["ui_tid"]=phaseOwner;
    {
        std::unique_lock lock(breadcrumbMutex,std::try_to_lock);
        if(lock.owns_lock()){
            event["breadcrumbs"]=breadcrumbs;
            event["audio_breadcrumbs"]=audioBreadcrumbs;
        }
        else event["breadcrumbs_unavailable"]=true;
    }
    persist(folder/"event.json",event.dump(2));
    for(const auto* name:{"session.json","player-build.json","phase.txt"}){
        std::error_code error;
        fs::copy_file(session/name,folder/name,error);
    }
    auto command=L"\""+helper.wstring()+L"\" --stall-dump "+
        std::to_wstring(GetCurrentProcessId())+L" \""+folder.wstring()+L"\"";
    STARTUPINFOW startup{};
    startup.cb=sizeof(startup);
    PROCESS_INFORMATION process{};
    if(CreateProcessW(helper.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&startup,&process)){
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }else{
        persist(folder/"capture-error.txt","Could not start PrappyReports (Windows "+std::to_string(GetLastError())+").");
    }
    try{pruneIncidents(folder.parent_path(),folder);}catch(...){}
}
void watchStalls(std::stop_token stop,const fs::path& helper){
    auto nextCapture=awakeMilliseconds();
    bool uiCaptured=false,audioPending=false;
    while(!stop.stop_requested()){
        const auto now=awakeMilliseconds();
        const auto heartbeat=uiHeartbeat.load();
        const auto age=now>=heartbeat?now-heartbeat:0;
        const bool uiStalled=heartbeat&&age>=8000;
        if(!uiStalled)uiCaptured=false;
        audioPending|=audioStall.exchange(false);
        if(!reported&&now>=nextCapture&&((uiStalled&&!uiCaptured)||audioPending)){
            try{captureStall(helper,uiStalled?"ui-stall":"audio-stall",age);}
            catch(...){OutputDebugStringA("Prappy could not save its stall report.\n");}
            uiCaptured=uiStalled;
            audioPending=false;
            nextCapture=now+30000;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}
void chain(std::exception_ptr pointer,Json& values,int depth=0){
    if(depth>=16){values.push_back({{"message","Nested exception depth limit"}});return;}
    try{if(pointer)std::rethrow_exception(pointer);else throw 0;}
    catch(const std::exception& e){
        values.push_back({{"type",typeid(e).name()},{"message",e.what()}});
        try{std::rethrow_if_nested(e);}catch(...){chain(std::current_exception(),values,depth+1);}
    }catch(...){values.push_back({{"type","non-std C++ exception"},{"message","No std::exception::what() available"}});}
}
}
void initialize(const fs::path& executable,const fs::path& reportRoot,bool interactive){
    dialogs=interactive;
    wchar_t module[32768]{};GetModuleFileNameW(nullptr,module,32768);
    wchar_t oldSearch[32768]{};GetEnvironmentVariableW(L"_NT_SYMBOL_PATH",oldSearch,32768);
    const auto symbolSearch=fs::path(module).parent_path().wstring()+L";"+executable.parent_path().wstring()+L";"+oldSearch;
    SetEnvironmentVariableW(L"_NT_SYMBOL_PATH",symbolSearch.c_str());
    if(reportRoot.empty()){
        wchar_t local[32768]{};if(!GetEnvironmentVariableW(L"LOCALAPPDATA",local,32768))throw std::runtime_error("LOCALAPPDATA is unavailable for fatal reporting.");
        root=fs::path(local)/L"Prappy"/L"Reports";
    }else root=fs::absolute(reportRoot);
    sessionIdentity=uuid();session=root/"sessions"/sessionIdentity;fs::create_directories(session);
    const auto manifest=executable.parent_path()/"player-build.json";
    if(fs::exists(manifest)){
        const auto build=Json::parse(read(manifest));buildIdentity=build.value("build_id",build.value("commit",std::string("development")));
        persist(session/"player-build.json",build.dump(2));
    }else buildIdentity="development";
    persist(session/"session.json",metadata().dump(2));
    emergency=CreateFileW((session/"emergency.txt").c_str(),FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr);
    if(emergency==INVALID_HANDLE_VALUE)throw std::runtime_error("Cannot open emergency fatal report.");
    phaseFile=CreateFileW((session/"phase.txt").c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(phaseFile==INVALID_HANDLE_VALUE)throw std::runtime_error("Cannot create live phase context.");
    phaseMapping=CreateFileMappingW(phaseFile,nullptr,PAGE_READWRITE,0,256,nullptr);
    phaseView=phaseMapping?static_cast<char*>(MapViewOfFile(phaseMapping,FILE_MAP_WRITE,0,0,256)):nullptr;
    if(!phaseView)throw std::runtime_error("Cannot map live phase context.");
    phaseOwner=GetCurrentThreadId();phase("startup");
    uiHeartbeat=awakeMilliseconds();
    std::set_terminate(terminateHandler);
    sessionCleanup=std::thread([]{try{pruneSessions();}catch(...){/* retain evidence if cleanup fails */}});
    ready=true;
    debuglog::setObserver(breadcrumb);
    watchdog=std::jthread(watchStalls,executable.parent_path()/L"PrappyReports.exe");
    breadcrumb("app.start",utf8(executable));
}
void phase(const char* value)noexcept{
    operation=value;
    if(phaseView&&GetCurrentThreadId()==phaseOwner){
        const int count=std::snprintf(phaseView,256,"last UI phase: %.160s; thread=%lu",value,phaseOwner);
        const size_t length=count>0?std::min<size_t>(count,255):0;
        std::memset(phaseView+length,' ',255-length);phaseView[255]='\n';
        if(std::strcmp(value,"editor.tick")==0||std::strcmp(value,"UI events")==0)
            uiHeartbeat=awakeMilliseconds();
    }
}
void breadcrumb(const std::string& category,const std::string& message)noexcept{
    if(!ready||reported)return;
    try{
        std::lock_guard lock(breadcrumbMutex);
        auto& history=category.starts_with("audio.")?audioBreadcrumbs:breadcrumbs;
        if(history.size()==128)history.pop_front();
        SYSTEMTIME time{};GetSystemTime(&time);
        char stamp[40]{};
        std::snprintf(stamp,sizeof(stamp),"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",time.wYear,time.wMonth,time.wDay,time.wHour,time.wMinute,time.wSecond,time.wMilliseconds);
        history.push_back({{"utc",stamp},{"category",category.substr(0,128)},{"message",message.substr(0,1024)}});
    }catch(...){/* diagnostics must never break normal playback */}
    if(category=="audio.stall")audioStall=true;
}
void fatal(const char* handler,std::exception_ptr error)noexcept{
    if(reported.exchange(true))return;
    try{
        const auto id=uuid();const auto folder=root/"incidents"/id;fs::create_directories(folder);
        auto record=metadata();record["incident_id"]=id;record["category"]="handled-fatal";record["handler"]=handler;
        // Capture BEFORE rethrow_exception/chain inspection: MSVC's exception_ptr
        // rethrow creates a new dispatch and otherwise replaces the original trace.
        auto trace=boost::stacktrace::stacktrace::from_current_exception();
        record["stack_origin"]=trace.empty()?"catch-site fallback":"initial throw";
        if(trace.empty())trace=boost::stacktrace::stacktrace();
        record["exceptions"]=Json::array();chain(error,record["exceptions"]);
        record["raw_stack"]=Json::array();for(const auto& frame:trace)record["raw_stack"].push_back(reinterpret_cast<uintptr_t>(frame.address()));
        record["stacktrace"]="Symbolization pending; raw throw-site addresses preserved.";
        persist(folder/"fatal.json",record.dump(2));
        record["stacktrace"]=boost::stacktrace::to_string(trace);
        persist(folder/"fatal.json",record.dump(2));
        saveEvent(folder,record);
    }catch(...){static constexpr char message[]="Fatal reporting failed; inspect any native dump and disk permissions.\r\n";emergencyWrite(message,sizeof(message)-1);warning("Prappy could not save its fatal report. Check disk space and permissions in LocalAppData\\Prappy\\Reports.");}
}
void finish(int code)noexcept{
    debuglog::setObserver(nullptr);
    ready=false;
    if(watchdog.joinable()){watchdog.request_stop();watchdog.join();}
    if(sessionCleanup.joinable())sessionCleanup.join();
    try{if(!session.empty()){auto record=metadata();record["exit_code"]=code;record["reason"]=reported?"handled-fatal":"normal";persist(session/"exit.json",record.dump(2));}}
    catch(...){warning("Prappy could not persist its exit status.");}
    if(phaseView){UnmapViewOfFile(phaseView);phaseView=nullptr;}
    if(phaseMapping){CloseHandle(phaseMapping);phaseMapping=nullptr;}
    if(phaseFile!=INVALID_HANDLE_VALUE){CloseHandle(phaseFile);phaseFile=INVALID_HANDLE_VALUE;}
    if(emergency!=INVALID_HANDLE_VALUE){CloseHandle(emergency);emergency=INVALID_HANDLE_VALUE;}
}
[[noreturn]] void assertion(const char* expression,const char* file,int line)noexcept{
    char message[1024]{};const int count=std::snprintf(message,sizeof(message),"Assertion failure: %.500s at %.400s:%d\r\n",expression,file,line);
    emergencyWrite(message,static_cast<DWORD>(std::clamp(count,0,static_cast<int>(sizeof(message)-1))));
    RaiseException(0xE0425052,EXCEPTION_NONCONTINUABLE,0,nullptr);TerminateProcess(GetCurrentProcess(),3);std::abort();
}
void imguiError(const char* message,const char* window,int frame)noexcept{
    try{
        const auto detail=std::string("frame=")+std::to_string(frame)+" window="+(window?window:"NULL")+" "+message;
        breadcrumb("imgui.error",detail);
        // Persist the first error of each frame, capped per run to avoid an
        // invalid Begin/End loop flooding the collector.
        static int previous=-1;static unsigned reports=0;
        if(ready&&frame!=previous&&reports<8){previous=frame;++reports;
            const auto id=uuid();
            auto event=metadata();event["incident_id"]=id;event["category"]="imgui.error";event["message"]=detail;
            saveEvent(root/"incidents"/id,std::move(event));
        }
    }catch(...){}
}
__declspec(noinline) void probeThrowSite(){throw std::runtime_error("Injected handled exception for crash reporting verification.");}
void probe(std::string_view kind){
    phase("crash-probe");
    if(kind=="handled"||kind=="handled-exception")probeThrowSite();
    if(kind=="third-party"){Json::object().at("missing");}
    if(kind=="unknown")throw 42;
    if(kind=="nested"){try{probeThrowSite();}catch(...){std::throw_with_nested(std::runtime_error("Outer injected failure"));}}
    if(kind=="access-violation"){
        auto* page=static_cast<volatile int*>(VirtualAlloc(nullptr,4096,MEM_COMMIT|MEM_RESERVE,PAGE_READONLY));if(!page)throw std::bad_alloc();*page=1;
    }
    if(kind=="assert")assertion("injected assertion",__FILE__,__LINE__);
    if(kind=="abort"){_set_abort_behavior(0,_WRITE_ABORT_MSG|_CALL_REPORTFAULT);std::abort();}
    if(kind=="terminate")std::terminate();
    if(kind=="worker"){std::thread thread([]{throw std::runtime_error("Injected worker failure");});thread.join();}
    if(kind=="imgui")imguiError("Injected recoverable ImGui error","CrashProbe",1);
    if(kind=="phase-load"){
        IO_COUNTERS before{},after{};GetProcessIoCounters(GetCurrentProcess(),&before);
        for(int i=0;i<100000;++i)phase("phase-load");
        GetProcessIoCounters(GetCurrentProcess(),&after);
        const auto writes=after.WriteOperationCount-before.WriteOperationCount;
        persist(root/"phase-io.json",Json{{"phase_updates",100000},{"write_operations",writes}}.dump(2));
        if(writes)throw std::runtime_error("UI phase updates performed file I/O.");
    }
}
}
