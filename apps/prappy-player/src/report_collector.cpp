#include <windows.h>
#include <dbgeng.h>
#include <dbghelp.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <algorithm>
#include <wrl/client.h>
#include <cstring>
#include <json.hpp>
namespace fs=std::filesystem;
using Json=nlohmann::json;
namespace {
struct StorageError:std::runtime_error{using std::runtime_error::runtime_error;};
struct UniqueHandle {
    HANDLE handle=INVALID_HANDLE_VALUE;
    explicit UniqueHandle(HANDLE value=INVALID_HANDLE_VALUE)noexcept:handle(value){}
    ~UniqueHandle(){if(handle&&handle!=INVALID_HANDLE_VALUE)CloseHandle(handle);}
    UniqueHandle(const UniqueHandle&)=delete;UniqueHandle& operator=(const UniqueHandle&)=delete;
    HANDLE get()const noexcept{return handle;}
    bool valid()const noexcept{return handle&&handle!=INVALID_HANDLE_VALUE;}
};
struct MappedDump {
    UniqueHandle file,mapping;
    void* view=nullptr;
    size_t length=0;
    explicit MappedDump(const fs::path& path)
        :file(CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)){
        if(!file.valid())throw std::runtime_error("Cannot open incident minidump.");
        LARGE_INTEGER bytes{};
        if(!GetFileSizeEx(file.get(),&bytes)||bytes.QuadPart<static_cast<LONGLONG>(sizeof(MINIDUMP_HEADER)))throw std::runtime_error("Truncated minidump header.");
        length=static_cast<size_t>(bytes.QuadPart);
        mapping.handle=CreateFileMappingW(file.get(),nullptr,PAGE_READONLY,0,0,nullptr);
        if(!mapping.valid())throw std::runtime_error("Cannot map incident minidump.");
        view=MapViewOfFile(mapping.get(),FILE_MAP_READ,0,0,0);
        if(!view)throw std::runtime_error("Cannot view incident minidump.");
        try{
            MINIDUMP_HEADER header{};std::memcpy(&header,view,sizeof(header));
            if(header.Signature!=MINIDUMP_SIGNATURE||header.StreamDirectoryRva>length||
               header.NumberOfStreams>(length-header.StreamDirectoryRva)/sizeof(MINIDUMP_DIRECTORY))throw std::runtime_error("Invalid minidump stream directory.");
            for(ULONG i=0;i<header.NumberOfStreams;++i){
                MINIDUMP_DIRECTORY entry{};std::memcpy(&entry,static_cast<const char*>(view)+header.StreamDirectoryRva+static_cast<size_t>(i)*sizeof(entry),sizeof(entry));
                if(entry.Location.Rva>length||entry.Location.DataSize>length-entry.Location.Rva)throw std::runtime_error("Minidump stream exceeds mapped file.");
            }
        }catch(...){UnmapViewOfFile(view);view=nullptr;throw;}
    }
    ~MappedDump(){if(view)UnmapViewOfFile(view);}
};
std::string read(const fs::path& p){std::ifstream in(p,std::ios::binary);return {std::istreambuf_iterator<char>(in),{}};}
void write(const fs::path& p,const std::string& bytes){
    if(bytes.size()>MAXDWORD)throw StorageError("Report attachment exceeds Win32 write length.");
    UniqueHandle file(CreateFileW(p.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr));
    if(!file.valid())throw StorageError("Cannot create report file.");
    DWORD count=0;const bool success=WriteFile(file.get(),bytes.data(),static_cast<DWORD>(bytes.size()),&count,nullptr)&&count==bytes.size()&&FlushFileBuffers(file.get());
    if(!success)throw StorageError("Cannot persist report file.");
}
struct Sink final:IDebugOutputCallbacks {
    bool quiet=true;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** out)override{
        if(!out)return E_POINTER;
        if(id==__uuidof(IUnknown)||id==__uuidof(IDebugOutputCallbacks)){*out=this;return S_OK;}
        *out=nullptr;return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef()override{return 1;} ULONG STDMETHODCALLTYPE Release()override{return 1;}
    HRESULT STDMETHODCALLTYPE Output(ULONG,PCSTR value)override{if(!quiet)std::cout<<value;return S_OK;}
};
bool failureLocation(IDebugControl* control,IDebugSymbols* symbols,const fs::path& dump){
    // A full-memory snapshot can be many gigabytes. Mapping it reserves a
    // virtual view instead of allocating and copying the entire dump to RAM.
    MappedDump bytes(dump);PMINIDUMP_DIRECTORY directory=nullptr;PVOID stream=nullptr;ULONG size=0;
    if(MiniDumpReadDumpStream(bytes.view,ExceptionStream,&directory,&stream,&size)&&size>=sizeof(MINIDUMP_EXCEPTION_STREAM)){
        MINIDUMP_EXCEPTION_STREAM exception{};std::memcpy(&exception,stream,sizeof(exception));
        std::cout<<"Fault: code=0x"<<std::hex<<exception.ExceptionRecord.ExceptionCode<<std::dec<<" thread="<<exception.ThreadId<<"\n";
        control->Execute(DEBUG_OUTCTL_IGNORE,".ecxr",DEBUG_EXECUTE_DEFAULT);
    }else{
        std::cout<<"Live snapshot: thread stacks at capture time\n";
        return false;
    }
    DEBUG_STACK_FRAME frames[128]{};ULONG count=0;
    if(FAILED(control->GetStackTrace(0,0,0,frames,128,&count)))return true;
    for(ULONG i=0;i<count;i++){
        char name[2048]{},file[4096]{};ULONG line=0;
        symbols->GetNameByOffset(frames[i].InstructionOffset,name,sizeof(name),nullptr,nullptr);
        if(FAILED(symbols->GetLineByOffset(frames[i].InstructionOffset,&line,file,sizeof(file),nullptr,nullptr)))continue;
        const std::string source=file,function=name;
        if(source.find("prappy-player\\src\\")==std::string::npos||function.find("reporting::assertion")!=std::string::npos||function.find("terminateHandler")!=std::string::npos)continue;
        std::cout<<"Failure location: "<<name<<" at "<<file<<":"<<line<<"\n";return true;
    }
    std::cout<<"Failure location: no application source frame resolved; inspect module/PDB details below.\n";
    return true;
}
void eventStacks(const Json& event,const fs::path& symbols,const std::string& search){
    const auto process=GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES|SYMOPT_UNDNAME|SYMOPT_DEFERRED_LOADS|SYMOPT_EXACT_SYMBOLS);
    if(!SymInitialize(process,search.c_str(),FALSE))throw std::runtime_error("Cannot initialize local symbol resolver.");
    struct Cleanup {HANDLE process;~Cleanup(){SymCleanup(process);}} cleanup{process};
    std::string build;
    if(event.contains("tags"))build=event["tags"].value("build_id",std::string{});
    if(event.contains("debug_meta"))for(const auto& image:event["debug_meta"].value("images",Json::array())){
        const auto original=fs::path(image.value("code_file",std::string{}));
        const auto archived=symbols/build/original.filename();
        const auto path=fs::exists(archived)?archived:original;
        if(!fs::exists(path))continue;
        const auto base=std::stoull(image.value("image_addr",std::string("0")),nullptr,0);
        const auto size=image.value("image_size",DWORD{});
        SymLoadModuleExW(process,nullptr,path.c_str(),nullptr,base,size,nullptr,0);
    }
    auto print=[&](const Json& stack){
        auto frames=stack.value("frames",Json::array());
        for(auto i=frames.rbegin();i!=frames.rend();++i){
            const auto address=std::stoull(i->value("instruction_addr",std::string("0")),nullptr,0);
            alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO)+2048]{};
            auto* symbol=reinterpret_cast<SYMBOL_INFO*>(storage);symbol->SizeOfStruct=sizeof(SYMBOL_INFO);symbol->MaxNameLen=2047;
            DWORD64 displacement=0;std::cout<<"0x"<<std::hex<<address<<std::dec<<" ";
            if(SymFromAddr(process,address,&displacement,symbol))std::cout<<symbol->Name;
            else std::cout<<"[unresolved]";
            IMAGEHLP_LINE64 line{};line.SizeOfStruct=sizeof(line);DWORD offset=0;
            if(SymGetLineFromAddr64(process,address,&offset,&line))std::cout<<" at "<<line.FileName<<":"<<line.LineNumber;
            std::cout<<"\n";
        }
    };
    if(event.contains("exception"))for(const auto& value:event["exception"].value("values",Json::array()))if(value.contains("stacktrace"))print(value["stacktrace"]);
    if(event.contains("threads"))for(const auto& value:event["threads"].value("values",Json::array()))if(value.contains("stacktrace")){std::cout<<"Thread "<<value.value("id",Json{})<<"\n";print(value["stacktrace"]);}
}
int analyze(const fs::path& folder,const fs::path& root){
    const auto eventFile=folder/"event.json";
    Json event=fs::exists(eventFile)?Json::parse(read(eventFile)):Json::object();
    std::cout<<"Incident: "<<folder.filename().string()<<"\n";
    if(fs::exists(folder/"phase.txt"))std::cout<<read(folder/"phase.txt")<<"\n";
    if(event.contains("exception"))for(const auto& e:event["exception"]["values"])std::cout<<e.value("type","")<<": "<<e.value("value","")<<"\n";
    const auto category=event.value("category",std::string{});
    if(category=="ui-stall"||category=="audio-stall"){
        std::cout<<category<<" UI thread="<<event.value("ui_tid",0UL)
            <<" last heartbeat age="<<event.value("ui_heartbeat_age_ms",0ULL)<<" ms\n";
        if(event.contains("audio_breadcrumbs"))std::cout<<event.at("audio_breadcrumbs").dump(2)<<"\n";
        if(fs::exists(folder/"capture-error.txt"))std::cout<<read(folder/"capture-error.txt")<<"\n";
    }
    const auto symbols=root/"symbols";std::string search;
    if(fs::exists(symbols))for(const auto& entry:fs::directory_iterator(symbols))if(entry.is_directory()){if(!search.empty())search+=';';search+=entry.path().string();}
    Microsoft::WRL::ComPtr<IDebugClient> client;
    Microsoft::WRL::ComPtr<IDebugControl> control;
    Microsoft::WRL::ComPtr<IDebugSymbols> debugSymbols;
    if(FAILED(DebugCreate(__uuidof(IDebugClient),reinterpret_cast<void**>(client.GetAddressOf()))))
        throw std::runtime_error("Cannot initialize Windows debug engine.");
    if(FAILED(client->QueryInterface(__uuidof(IDebugControl),reinterpret_cast<void**>(control.GetAddressOf())))||
       FAILED(client->QueryInterface(__uuidof(IDebugSymbols),reinterpret_cast<void**>(debugSymbols.GetAddressOf()))))
        throw std::runtime_error("Windows debug engine lacks control or symbol interfaces.");
    Sink sink;
    if(FAILED(client->SetOutputCallbacks(&sink)))throw std::runtime_error("Cannot configure local debug output.");
    struct CallbackScope {IDebugClient* client;~CallbackScope(){client->SetOutputCallbacks(nullptr);}} callbackScope{client.Get()};
    debugSymbols->SetSymbolPath(search.c_str());
    debugSymbols->SetImagePath(search.c_str());
    HRESULT result=S_OK;
    if(fs::exists(folder/"crash.dmp")){
        MappedDump validated(folder/"crash.dmp");
        result=client->OpenDumpFile((folder/"crash.dmp").string().c_str());if(SUCCEEDED(result))result=control->WaitForEvent(0,INFINITE);
        if(SUCCEEDED(result)){
            control->Execute(DEBUG_OUTCTL_IGNORE,".lines -e",DEBUG_EXECUTE_DEFAULT);
            const bool hasException=failureLocation(control.Get(),debugSymbols.Get(),folder/"crash.dmp");
            sink.quiet=false;
            result=control->Execute(DEBUG_OUTCTL_THIS_CLIENT,hasException?
                ".ecxr; ~* kn; lm e; lmv m PrappyPlayer; lmv m prappy_crash_probe":
                "~* kn; lm e; lmv m PrappyPlayer",DEBUG_EXECUTE_DEFAULT);
        }
    }else{
        // Handled exceptions already carry their throw-site trace, resolved before teardown.
        const auto fatalFile=folder/"fatal.json";
        if(fs::exists(fatalFile)){const auto fatal=Json::parse(read(fatalFile));std::cout<<fatal.dump(2)<<"\n";}
        else{eventStacks(event,symbols,search);std::cout<<"Event metadata:\n"<<event.dump(2)<<"\n";}
    }
    return FAILED(result)?2:0;
}
int snapshot(DWORD pid,const fs::path& folder,bool stall=false){
    UniqueHandle process(OpenProcess(PROCESS_QUERY_INFORMATION|PROCESS_VM_READ|PROCESS_DUP_HANDLE,FALSE,pid));
    if(!process.valid())throw std::runtime_error("Cannot open snapshot target (Windows "+std::to_string(GetLastError())+").");
    fs::create_directories(folder);
    UniqueHandle file(CreateFileW((folder/"crash.dmp").c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
    if(!file.valid())throw std::runtime_error("Snapshot destination must not already contain a dump.");
    const auto flags=static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo|MiniDumpWithUnloadedModules|
        (stall?MiniDumpNormal:MiniDumpWithFullMemory|MiniDumpWithHandleData));
    const bool success=MiniDumpWriteDump(process.get(),pid,file.get(),flags,nullptr,nullptr,nullptr)!=FALSE;
    const auto error=success?ERROR_SUCCESS:GetLastError();FlushFileBuffers(file.get());
    if(!success)throw std::runtime_error("Snapshot failed (Windows "+std::to_string(error)+").");
    if(stall)return 0;
    wchar_t path[32768]{};DWORD length=32768;
    Json event={{"exception",{{"values",Json::array({{{"type","ManualSnapshot"},{"value","Live full-memory snapshot; no original exception context is implied."}}})}}},{"pid",pid}};
    if(QueryFullProcessImageNameW(process.get(),0,path,&length)){
        const auto manifest=fs::path(path).parent_path()/"player-build.json";
        if(fs::exists(manifest)){const auto build=Json::parse(read(manifest));event["tags"]={{"build_id",build.value("build_id",std::string{})}};write(folder/"player-build.json",build.dump(2));}
    }
    write(folder/"event.json",event.dump(2));std::cout<<"Full snapshot saved to "<<folder.string()<<"\n";return 0;
}
}
int wmain(int argc,wchar_t** argv){
    try{
        if(argc==4&&std::wstring(argv[1])==L"--snapshot")return snapshot(static_cast<DWORD>(std::stoul(argv[2])),fs::absolute(argv[3]));
        if(argc==4&&std::wstring(argv[1])==L"--stall-dump"){
            const auto folder=fs::absolute(argv[3]);
            try{return snapshot(static_cast<DWORD>(std::stoul(argv[2])),folder,true);}
            catch(const std::exception& error){write(folder/"capture-error.txt",error.what());return 1;}
        }
        if(argc>=3&&std::wstring(argv[1])==L"--analyze"){
            const auto folder=fs::absolute(argv[2]);return analyze(folder,argc==4?fs::absolute(argv[3]):folder.parent_path().parent_path());
        }
        std::cerr<<"PrappyReports --analyze INCIDENT [ROOT] | --snapshot PID NEW_FOLDER\n";return 2;
    }catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
}
