#include "sample_workspace.h"
#include "prepared_requests.h"
#include "state_io.h"
#include "evaluation_state.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "debug_log.h"
#include "implot.h"
#include "waveform_view.h"
#include <fstream>
#include <sstream>
#include <iomanip>
namespace sampling {
namespace {
bool input(const char* label,std::string& value,size_t limit=4096) {
    std::array<char,4096> buffer{};std::copy_n(value.data(),std::min(value.size(),buffer.size()-1),buffer.data());
    if(ImGui::InputText(label,buffer.data(),std::min(limit,buffer.size()))){value=buffer.data();return true;}return false;
}
std::string encode(const std::string& s) {
    std::string out;const char* hex="0123456789ABCDEF";
    for(unsigned char c:s) {if(std::isalnum(c)||c=='-'||c=='_'||c=='.')out+=static_cast<char>(c);else{out+='%';out+=hex[c>>4];out+=hex[c&15];}}return out;
}
std::string endpoint(const std::string& library){return "/v1/libraries/"+library;}
Json strings(const std::string& text){Json out=Json::array();std::istringstream in(text);for(std::string s;std::getline(in,s,',');){s=trim(s);if(!s.empty())out.push_back(s);}return out;}
std::string show(const Json& j){if(j.is_string())return j.get<std::string>();if(j.is_array()){std::string out;for(const auto& v:j){if(!out.empty())out+=", ";out+=v.get<std::string>();}return out;}return j.is_null()?"":j.dump();}
int timeLabel(double x,char* buffer,int size,void* rate){return std::snprintf(buffer,static_cast<size_t>(size),"%.4fs",x/static_cast<double>(*static_cast<Frame*>(rate)));}
}
Workspace::Workspace(fs::path d,std::function<void()> n,PcmBudget memory,Client::Transport transport):directory(std::move(d)),notify(std::move(n)),pcmBudget(std::move(memory)),backendTransport(std::move(transport)){
    evaluationTrial=!stateio::evaluationState(directory).is_null();readOnly=evaluationTrial;
    tokenFile=utf8(fs::path(L"\\\\wsl.localhost\\ubuntu26-dev\\home\\home\\.config\\audioharvest\\server.token"));try{restore();}catch(const std::exception& e){storageBlocked=true;storageError=e.what();}
}
Workspace::~Workspace(){
    try{closeNativeSession();}catch(const std::exception& e){OutputDebugStringA(e.what());}
    // Failing to enqueue a decoder close must not lose independently
    // recoverable drafts and pending-save state during the final persist.
    try{persist();}catch(const std::exception& e){OutputDebugStringA(e.what());}
}
void Workspace::get(std::string tag,std::string path){
    if(!client)return;
    Json context=tag=="sampleMetadata"?draftSnapshot():Json();
    Request request{std::move(tag),"GET",std::move(path),context,generation,{}};
    if(request.tag=="capture"&&capture.is_object()&&rate>0&&request.path==audioEndpoint()){
        const auto cache=connection.resumeDirectory,shared=connection.sharedResumeDirectory;
        const auto scope=connection.url+"\n"+utf8(connection.credentialFile),target=request.path;
        const auto expected=Json{{"capture_id",capture.at("id")},{"original",capture.at("blob_sha256")},
            {"seconds",static_cast<double>(editor.span.start)/rate}};
        const auto memory=pcmBudget;
        request.localWork=[cache,shared,scope,target,expected,memory](Reply& reply,std::stop_token stop){
            resume_audio::read(cache,scope,target,expected,memory,reply,stop);
            if(!reply.status&&!shared.empty())resume_audio::read(shared,scope,target,expected,memory,reply,stop);
        };
    }
    client->submit(std::move(request));
}
void Workspace::connect(){
    if(client)stopTransport(false);
    connectionAttempted=true;connectionReady=false;
    try{
        connection.url=serverUrl;
        connection.token.clear();connection.credentialFile=stateio::pathFromText(tokenFile);
        stateio::evaluationConnection(directory,connection.url,connection.credentialFile);
        connection.startWorkstation=serverUrl=="http://127.0.0.1:8765";
        connection.resumeDirectory=directory/"editor-pcm-v1";
        connection.sharedResumeDirectory=directory/"song-pcm-v1";
        client=std::make_unique<Client>(connection,notify,backendTransport);get("capabilities","/v1/capabilities");notice="Connecting...";
        stateio::write(directory/"sampling-connection.json",Json{{"url",serverUrl},{"token_file",tokenFile},{"library",library}}.dump(2));
    }catch(const std::exception& e){notice=e.what();}
}
void Workspace::browse(){
    if(library.empty())return;
    const std::string route=tab==0?"/recordings":tab==1?"/regions":"/collections";
    browsePath=endpoint(library)+route+"?q="+encode(libraryQuery)+"&facet="+encode(facet)+"&value="+encode(facetValue)+"&limit=100&offset="+std::to_string(browseOffset);
    get("browse",browsePath);
    get("collections",endpoint(library)+"/collections");
}
void Workspace::openCapture(Json item,std::optional<Span> selected,std::optional<Frame> cue){
    stash();stopTransport();++generation;++waveformRevision;overviewBins.clear();detailBins.clear();contextManifest=nullptr;contextBins.clear();contextPath.clear();detailPath.clear();overviewDue={};envelope.clear();displayEnvelope.clear();projectedGain=-1;analysisJob.clear();
    capture=std::move(item);sourceLibrary=library;activeDraft.clear();region=nullptr;selectionDefined=false;sourceRegions=Json::array();
    closeNativeSession();beats.clear();onsets.clear();anchors.clear();overview=nullptr;timing=nullptr;gridId.clear();gridRevision=0;
    rate=capture.at("timeline").at("sample_rate");transport.rate=rate;
    const Frame total=capture.at("timeline").at("frame_count").get<Frame>();
    auto& ws=sampleLibrary.open(sourceRef(),total);const auto active=ws.active;const auto view=ws.view;
    editor.reset(total,{0,std::min<Frame>(total,rate*4)});metadata=capture.value("metadata",Json::object());metadataTarget.clear();metadataRevision=0;metadataTargetRevision=1;
    metadataFields(metadata.value("effective",Json::object()));regionName=capture.at("recording").value("title","Sample")+" sample";kind="unknown";
    const Json savedAudio=preparedManifest.is_object()?preparedManifest.value("region",Json()):Json();
    if(!active.empty()&&!cue&&savedAudio.is_null())activateDraft(active,false);
    transport.scope=static_cast<PlaybackScope>(view.value("scope",0));transport.loop=view.value("loop",true);transport.follow=view.value("follow",false);
    snapMode=view.value("snap",0);amplitude.mode=static_cast<AmplitudeMode>(view.value("amplitude_mode",0));amplitude.gain=AmplitudeScale::bounded(view.value("amplitude_gain",1.));
    viewportStart=view.value("viewport_start",0.);viewportEnd=view.value("viewport_end",static_cast<double>(std::min<Frame>(total,rate*6)));
    if(selected)newDraft(*selected,false,false);
    transport.range=transport.bounds(editor.span,total);transport.cursor=selected?transport.range.start:std::clamp<Frame>(view.value("cursor",transport.range.start),0,total-1);fit=true;
    if(cue){activeDraft.clear();ws.active.clear();region=nullptr;selectionDefined=false;transport.scope=PlaybackScope::Recording;
        const Frame start=std::clamp<Frame>(*cue,0,std::max<Frame>(0,total-std::min(total,rate*4)));editor.reset(total,{start,std::min(total,start+rate*4)});
        transport.cursor=std::clamp<Frame>(*cue,0,total-1);viewportStart=static_cast<double>(std::max<Frame>(0,*cue-rate*3));viewportEnd=static_cast<double>(std::min(total,*cue+rate*3));}
    if(!savedAudio.is_null())chooseRegion(savedAudio);else loadDetails();fetchSourceRegions();draftDirty=true;persistDue=std::chrono::steady_clock::now();
}
std::string Workspace::audioEndpoint()const{
    if(!region.is_null()){
        const auto& saved=region.at("span");
        if(editor.span.start>=saved.at("start_frame").get<Frame>() &&
           editor.span.end<=saved.at("end_frame").get<Frame>())
            return endpoint(sourceLibrary)+"/regions/"+region.at("id").get<std::string>()+"/revisions/"+std::to_string(region.at("revision").get<int>())+"/audio";
    }
    return endpoint(sourceLibrary)+"/captures/"+capture.at("id").get<std::string>()+"/audio";
}
void Workspace::loadDetails(bool refresh){
    if(capture.is_null()||!client)return;
    const auto base=audioEndpoint();
    if(descriptorPath!=base)selectAudioEndpoint(base);
    if(preparedManifest.is_null()){get("capture",base);return;}
    const auto verifiedCoverage=audioCoverage();
    if(!verifiedCoverage)throw std::runtime_error("Audio descriptor does not match the active source clock or coverage.");
    if(!nativeSession){
        resetNativeSession();
        const Frame first=std::max(editor.span.start,verifiedCoverage->start);
        const Frame last=std::min(editor.span.end,verifiedCoverage->end);
        if(first<last){nativePlayback->start({first,last},first,false,true);nativePlayback->cache({first,last});}
    }
    loadOverview();
    if(preparedManifest.is_object()&&preparedManifest.value("access_mode",std::string{})=="frozen") {
        if(contextManifest.is_null()) {
            if(contextPath.empty()||refresh){contextPath=endpoint(sourceLibrary)+"/captures/"+capture.at("id").get<std::string>()+"/audio";get("context-descriptor",contextPath);}
        } else {
            const auto range=waveformRange(viewportStart,viewportEnd,editor.total);
            int level=-12;Frame stride=1;while(prepared::ceilDivPositive(range.end-range.start,stride)>1024){++level;stride*=2;}
            const Frame first=range.start/stride,last=(range.end-1)/stride+1;
            const auto path=endpoint(sourceLibrary)+"/captures/"+capture.at("id").get<std::string>()+"/audio/waveform?source_key="+contextManifest.at("source_key").get<std::string>()+"&timeline="+capture.at("timeline_id").get<std::string>()+"&level="+std::to_string(level)+"&start="+std::to_string(first)+"&count="+std::to_string(last-first);
            if(path!=contextPath||refresh){contextPath=path;client->submit({"source-waveform","GET",path,{{"source_key",contextManifest.at("source_key")},{"timeline_id",capture.at("timeline_id")},{"channels",contextManifest.at("channels")},{"start_bin",first},{"bin_count",last-first},{"frames_per_bin",stride},{"level",level},{"overview",false},{"context",true}},generation,{}});}
        }
    }
    const auto range=waveformRange(viewportStart,viewportEnd,editor.total);
    const Frame start=std::max(range.start,verifiedCoverage->start),end=std::min(range.end,verifiedCoverage->end);
    if(end<=start)return;
    int level=-12;Frame stride=1;while(prepared::ceilDivPositive(end-start,stride)>1024){++level;stride*=2;}
    const Frame first=start/stride,last=(end-1)/stride+1;
    const auto path=base+"/waveform?source_key="+preparedManifest.at("source_key").get<std::string>()+"&timeline="+capture.at("timeline_id").get<std::string>()+
        "&level="+std::to_string(level)+"&start="+std::to_string(first)+"&count="+std::to_string(last-first);
    if(path!=detailPath||refresh){
        detailPath=path;
        client->submit({"source-waveform","GET",path,{{"source_key",preparedManifest.at("source_key")},{"timeline_id",capture.at("timeline_id")},
            {"channels",preparedManifest.at("channels")},{"start_bin",first},{"bin_count",last-first},{"frames_per_bin",stride},{"level",level},{"overview",false}},generation,{}});
    }
}
void Workspace::loadOverview(){
    const bool frozen=preparedManifest.is_object()&&preparedManifest.value("access_mode",std::string{})=="frozen";
    const auto& source=frozen?contextManifest:preparedManifest;
    if(source.is_null())return;
    if(!source.contains("waveform")){
        if(overviewDue==std::chrono::steady_clock::time_point{})overviewDue=std::chrono::steady_clock::now()+std::chrono::seconds(1);
        return;
    }
    overviewDue={};if(!overviewBins.empty())return;
    int level=0;Frame stride=4096;while(prepared::ceilDivPositive(editor.total,stride)>2048){++level;stride*=2;}
    const Frame count=prepared::ceilDivPositive(editor.total,stride);
    const auto path=(frozen?endpoint(sourceLibrary)+"/captures/"+capture.at("id").get<std::string>()+"/audio":audioEndpoint())+"/waveform?source_key="+source.at("source_key").get<std::string>()+"&timeline="+capture.at("timeline_id").get<std::string>()+
        "&level="+std::to_string(level)+"&start=0&count="+std::to_string(count);
    client->submit({"source-waveform","GET",path,{{"source_key",source.at("source_key")},{"timeline_id",capture.at("timeline_id")},
        {"channels",source.at("channels")},{"start_bin",0},{"bin_count",count},{"frames_per_bin",stride},{"level",level},{"overview",true},{"context",frozen}},generation,{}});
}
void Workspace::metadataFields(const Json& values){editedFacets.clear();fields=Json::object();for(const char* key:{"title","artist","album","date","genres","moods","instruments","roles","tags","uses","key","tempo_bpm","energy","notes","character"})fields[key]=values.contains(key)?show(values[key]):"";}
Json Workspace::humanFacts(bool forSample)const{
    if(forSample && !metadataTarget.empty() && (region.is_null() || metadataTarget!=region.at("id").get<std::string>()))return Json::array();
    Json chosen=Json::object();
    for(const auto& fact:(metadataTarget.empty()?Json::array():metadata.value("facts",Json::array())))if(fact.value("origin","")=="human")chosen[fact.at("facet").get<std::string>()]=fact;
    for(auto it=fields.begin();it!=fields.end();++it){
        if(!editedFacets.contains(it.key()))continue;
        const auto text=trim(it.value().get<std::string>());
        if(text.empty()){chosen[it.key()]={{"facet",it.key()},{"value",nullptr},{"origin","human"},{"state","rejected"}};continue;}
        Json value=text;
        if(it.key()=="tempo_bpm"||it.key()=="energy")value=std::stod(text);
        else if(it.key()=="genres"||it.key()=="moods"||it.key()=="instruments"||it.key()=="roles"||it.key()=="tags"||it.key()=="uses")value=strings(text);
        chosen[it.key()]={{"facet",it.key()},{"value",value},{"origin","human"},{"state","accepted"}};
    }
    Json facts=Json::array();for(const auto& fact:chosen)facts.push_back(fact);return facts;
}
void Workspace::sendPending(Json& entry,std::shared_ptr<const NativeSession::Clip> clip){
    Request request{"command","POST",endpoint(entry.at("library"))+(entry.at("command").at("operation")=="region.save"?"/native-saves":"/commands"),entry.at("command"),generation,{}};
    request.upload=std::move(clip);request.incomingMemory=pcmBudget.reserve(2*1024*1024);
    entry["sending"]=false;entry["stage"]="upload";persist();entry["sending"]=true;
    try{client->submit(std::move(request));}catch(...){entry["sending"]=false;throw;}
}
void Workspace::command(std::string operation,Json payload){
    if(readOnly){notice="Read-only trial: edits are not saved.";return;}
    if(!client||!connectionReady||library.empty()){notice="Connect before saving; your draft is retained.";return;}
    if(!supportedOperations.contains(operation)){notice="This action is not available in this trial.";return;}
    Json body={{"request_id",uuid()},{"operation",operation},{"payload",std::move(payload)}};
    if(operation!="region.save"){
        pending.push_back({{"library",library},{"command",body},{"draft",draftSnapshot()}});
        sendPending(pending.back());notice="Submitting command...";return;
    }
    if(!nativeSave){notice="Native saving is unavailable.";return;}
    if(activeDraft.empty())newDraft(editor.span);
    stash();
    const auto& draft=sampleLibrary.draft(sourceRef(),activeDraft);
    if(!draft.saving&&!draft.dirty()){notice="Sample is already saved.";return;}
    if(draft.saving){
        body=draft.saving->command;
        const auto row=std::find_if(pending.begin(),pending.end(),[&](const auto& p){return p.at("command").at("request_id")==body.at("request_id");});
        if(row!=pending.end()&&row->value("sending",false)){notice="Saving sample...";return;}
    }else{
        if(!audioReady()||!nativeSession)throw std::runtime_error("Selected audio is not ready to save.");
        body["source_key"]=preparedManifest.at("source_key");body["source_region"]=nullptr;
        const auto frozen=preparedManifest.value("region",Json());
        if(!frozen.is_null())body["source_region"]={{"id",frozen.at("id")},{"revision",frozen.at("revision")}};
        const bool metadataOnly=!frozen.is_null()&&body.at("payload").contains("id")&&body.at("payload").at("id")==frozen.at("id")&&
            body.at("payload").at("expected")==frozen.at("revision")&&body.at("payload").at("span").at("start_frame")==frozen.at("span").at("start_frame")&&
            body.at("payload").at("span").at("end_frame")==frozen.at("span").at("end_frame");
        body["pcm_sha256"]=metadataOnly?Json():Json("");body["decoder_epoch"]=nullptr;
    }
    std::shared_ptr<const NativeSession::Clip> clip;
    if(!body.at("pcm_sha256").is_null()){
        if(!nativeSession)throw std::runtime_error("Reopen the pending source before uploading its audio.");
        const Frame first=body.at("payload").at("span").at("start_frame"),last=body.at("payload").at("span").at("end_frame");
        clip=nativePlayback?nativePlayback->saveClip(first,last):nativeSession->clip(first,last);
        if(clip->sourceKey!=body.at("source_key").get<std::string>()||clip->timeline!=body.at("payload").at("timeline_id").get<std::string>())throw std::runtime_error("The retained audio belongs to a different pending source.");
        if(body.at("decoder_epoch").is_null())body["decoder_epoch"]=clip->decoderEpoch;
    }
    body=sampleLibrary.beginSave(sourceRef(),activeDraft,std::move(body));
    auto row=std::find_if(pending.begin(),pending.end(),[&](const auto& p){return p.at("command").at("request_id")==body.at("request_id");});
    if(row==pending.end()){
        pending.push_back({{"library",sourceLibrary},{"command",body},{"draft",draftSnapshot()},{"source",sourceRef().json()},{"draft_id",activeDraft}});
        row=std::prev(pending.end());
    }
    if(clip){
        (*row)["stage"]="hashing";(*row)["sending"]=false;persist();
        Request request{"native-save-hash","LOCAL","",body,generation,{}};request.upload=std::move(clip);
        request.incomingMemory=pcmBudget.reserve(2*1024*1024);(*row)["sending"]=true;
        try{client->submit(std::move(request));}catch(...){(*row)["sending"]=false;throw;}
        notice="Preparing sample save...";
    }else{sendPending(*row);notice="Saving sample metadata...";}
}
Json Workspace::draftSnapshot()const{
    return {{"span",{editor.span.start,editor.span.end}},{"name",regionName},{"kind",kind},{"fields",fields},{"edited_facets",editedFacets},{"metadata_target",metadataTarget}};
}
void Workspace::discardConflicts(){
    pending.erase(std::remove_if(pending.begin(),pending.end(),[&](const auto& row){return row.at("library")==library&&row.value("conflict",false)&&(!row.contains("draft_id")||row.at("draft_id")==activeDraft);}),pending.end());
}
SourceRef Workspace::sourceRef()const{return {sourceLibrary,capture.at("id"),capture.at("timeline_id")};}
DraftValue Workspace::draftValue()const{
    return {editor.span,{{"name",regionName},{"kind",kind},{"fields",fields},{"edited_facets",editedFacets},
        {"metadata",metadata},{"metadata_target",metadataTarget},{"metadata_target_revision",metadataTargetRevision},{"metadata_revision",metadataRevision}}};
}
void Workspace::stash(){
    if(capture.is_null()||sourceLibrary.empty())return;
    auto& ws=sampleLibrary.open(sourceRef(),editor.total);
    if(!activeDraft.empty())sampleLibrary.edit(sourceRef(),activeDraft,draftValue());
    ws.active=activeDraft;
    ws.view={{"capture",capture},{"viewport_start",viewportStart},{"viewport_end",viewportEnd},{"snap",snapMode},
        {"span_start",editor.span.start},{"span_end",editor.span.end},
        {"loop",transport.loop},{"scope",static_cast<int>(transport.scope)},{"follow",transport.follow},
        {"amplitude_mode",static_cast<int>(amplitude.mode)},{"amplitude_gain",amplitude.gain},{"cursor",transport.cursor}};
}
void Workspace::activateDraft(const std::string& id,bool fetch){
    stopTransport();activeDraft=id;auto& ws=sampleLibrary.at(sourceRef());ws.active=id;
    const auto& d=ws.drafts.at(id);const auto& a=d.value.attributes;
    rate=capture.at("timeline").at("sample_rate");transport.rate=rate;
    editor.reset(ws.total,d.value.span);editor.dirty=d.dirty();selectionDefined=true;
    regionName=a.value("name",std::string("Sample"));kind=a.value("kind",std::string("unknown"));
    fields=a.value("fields",Json::object());editedFacets=a.value("edited_facets",Json::array()).get<std::set<std::string>>();
    metadata=a.value("metadata",Json::object());metadataTarget=a.value("metadata_target",std::string{});
    metadataTargetRevision=a.value("metadata_target_revision",1);metadataRevision=a.value("metadata_revision",0);
    const auto savedSpan=d.baseline?d.baseline->span:d.value.span;
    region=d.region?Json{{"id",d.region->id},{"revision",d.region->revision},{"capture_id",sourceRef().capture},{"timeline_id",sourceRef().timeline},
        {"name",regionName},{"kind",kind},{"span",{{"start_frame",savedSpan.start},{"end_frame",savedSpan.end}}}}:Json();
    viewportStart=static_cast<double>(std::max<Frame>(0,editor.span.start-rate));viewportEnd=static_cast<double>(std::min(editor.total,editor.span.end+rate));
    fit=true;transport.range=transport.bounds(editor.span,editor.total);transport.cursor=transport.range.start;
    if(fetch){if(nativeSession&&!nativeSession->covers(editor.span.start,editor.span.end))closeNativeSession();loadDetails();}draftDirty=true;
    if(d.region&&!d.dirty()&&!d.saving)get("sampleMetadata",endpoint(sourceLibrary)+"/metadata/"+d.region->id+"?revision="+std::to_string(d.region->revision));
}
void Workspace::newDraft(Span span,bool variant,bool fetch){
    stash();auto value=draftValue();value.span=span;
    value.attributes["metadata_target"]="";value.attributes["metadata_revision"]=0;
    const auto id=sampleLibrary.select(sourceRef(),value,uuid(),variant);activateDraft(id,fetch);
    transport.scope=PlaybackScope::Selection;transport.loop=true;transport.range=span;transport.cursor=span.start;
}
void Workspace::fetchSourceRegions(size_t offset){
    if(capture.is_null()||!client)return;sourceRegionOffset=offset;
    get("sourceRegions",endpoint(sourceLibrary)+"/captures/"+capture.at("id").get<std::string>()+"/regions?timeline="+capture.at("timeline_id").get<std::string>()+"&limit=100&offset="+std::to_string(offset));
}
void Workspace::chooseRegion(const Json& item){
    stash();DraftValue value{{item.at("span").at("start_frame"),item.at("span").at("end_frame")},
        {{"name",item.at("name")},{"kind",item.at("kind")},{"fields",Json::object()},{"edited_facets",Json::array()},
         {"metadata",item.value("metadata",Json::object())},{"metadata_target",item.at("id")},
         {"metadata_target_revision",item.at("revision")},{"metadata_revision",item.value("metadata",Json::object()).value("revision",0)}}};
    const auto id=sampleLibrary.selectSaved(sourceRef(),item,value,uuid());transport.scope=PlaybackScope::Selection;activateDraft(id);
    if(fields.empty())metadataFields(metadata.value("effective",Json::object()));
}
void Workspace::persist(){
    if(storageBlocked)return;
    if(readOnly){draftDirty=false;persistedSpan=editor.span;return;}
    stash();
    Json data={{"workspaces",sampleLibrary.json()},{"active_source",capture.is_null()?Json():sourceRef().json()},
        {"open",open},{"commands",pending},{"browser_library",library},{"search",libraryQuery},{"facet",facet},{"facet_value",facetValue},
        {"tab",tab},{"offset",browseOffset},{"gain",previewGain},{"source_handoff",handoff.snapshot()},
        {"source_handoff_source",pendingMark?Json{{"library",pendingMark->source.library},{"capture",pendingMark->source.capture},
            {"asset",pendingMark->asset},{"timeline",pendingMark->timeline},{"sample_rate",pendingMark->rate}}:Json()}};
    stateio::write(directory/"sample-workspaces.json",data.dump(2));draftDirty=false;persistedSpan=editor.span;
}
void Workspace::restore(){
    try{auto config=Json::parse(stateio::read(directory/"sampling-connection.json"));serverUrl=config.at("url");tokenFile=config.at("token_file");library=config.value("library","");}catch(const std::exception&){}
    const auto path=directory/"sample-workspaces.json";if(!fs::exists(path))return;
    // Invalid state must be visible, never silently replaced by an empty library.
    auto data=Json::parse(stateio::read(path));sampleLibrary=SampleLibrary::parse(data.at("workspaces"));pending=data.at("commands");open=data.at("open");
    library=data.at("browser_library");libraryQuery=data.at("search");facet=data.at("facet");facetValue=data.at("facet_value");tab=data.at("tab");browseOffset=data.at("offset");previewGain=data.at("gain");
    handoff.restore(data.value("source_handoff",Json()));
    if(const auto& intent=handoff.current()){
        const auto& source=data.at("source_handoff_source");
        prepared::SourceRef identity{source.at("library"),source.at("capture")};identity.validate();
        const Frame nativeRate=source.at("sample_rate");
        if(nativeRate<1||nativeRate>768000)throw std::runtime_error("Invalid pending source rate.");
        pendingMark=PlayingSongMark{identity,source.at("asset"),source.at("timeline"),nativeRate,
            static_cast<Frame>(std::llround(intent->cue*static_cast<double>(nativeRate))),intent->ticket};
    }
    preparedManifest=nullptr;
    if(data.at("active_source").is_null())return;
    const auto source=SourceRef::parse(data.at("active_source"));auto& ws=sampleLibrary.at(source);sourceLibrary=source.library;
    capture=ws.view.at("capture");
    if(capture.at("id")!=source.capture||capture.at("timeline_id")!=source.timeline||capture.at("timeline").at("frame_count")!=ws.total)throw std::runtime_error("Workspace capture does not match its canonical source.");
    rate=capture.at("timeline").at("sample_rate");transport.rate=rate;
    editor.reset(ws.total,{ws.view.value("span_start",Frame{0}),ws.view.value("span_end",std::min<Frame>(rate*4,ws.total))});
    transport.scope=static_cast<PlaybackScope>(ws.view.value("scope",0));transport.loop=ws.view.value("loop",true);transport.follow=ws.view.value("follow",false);
    snapMode=ws.view.value("snap",0);amplitude.mode=static_cast<AmplitudeMode>(ws.view.value("amplitude_mode",0));amplitude.gain=AmplitudeScale::bounded(ws.view.value("amplitude_gain",1.));
    if(!ws.active.empty())activateDraft(ws.active);
    transport.cursor=std::clamp<Frame>(ws.view.value("cursor",transport.cursor),0,ws.total-1);
    viewportStart=ws.view.value("viewport_start",0.);viewportEnd=ws.view.value("viewport_end",static_cast<double>(rate*4));fit=true;
    notice="Opening saved sample...";
}
void Workspace::returnToPlayer(){
    handoff.cancel();pendingMark.reset();
    auto cursor=transport.cursor;
    if(transport.engaged()){const auto current=nativePlayback?nativePlayback->state():NativePlayback::State{};if(current.submitted>0)cursor=current.cursor;}
    stopTransport();transport.cursor=cursor;open=false;nativeSession.reset();nativePlayback.reset();incomingPlayback.reset();incomingPrefetched=false;persist();
}
void Workspace::prefetch(Audio& audio,std::optional<SecondsSpan> selection){
    if(open)return;
    const auto cancel=[&]{if(speculativePlayback){if(speculativePlayback==audio.native)speculativePlayback->clearCache();else speculativePlayback->stop();speculativePlayback.reset();}};
    if(!selection||!audio.loaded||!audio.native||audio.native->descriptor().is_null()){cancel();return;}
    const auto& d=audio.native->descriptor();const auto hz=prepared::integer(d.at("sample_rate")),frames=prepared::integer(d.at("frame_count"));
    if(!std::isfinite(selection->start)||!std::isfinite(selection->end)||selection->start<0||selection->end<=selection->start||selection->end>audio.duration){cancel();return;}
    const Frame first=std::min(frames-1,static_cast<Frame>(std::llround(selection->start*hz)));
    const Span window{first,std::min({frames,first+hz*30,static_cast<Frame>(std::llround(selection->end*hz))})};
    if(window.end<=window.start){cancel();return;}
    if(!speculativePlayback||speculativePlayback->reference()!=audio.native->reference()||
        speculativePlayback->descriptor().at("source_key")!=d.at("source_key")||!speculativePlayback->retainsOrRequests(first)){
        cancel();
        if(audio.native->retainsOrRequests(first))speculativePlayback=audio.native;
        else{
            if(pcmBudget.limit()-pcmBudget.used()<8*1024*1024)return;
            speculativePlayback=std::make_shared<NativePlayback>(audio.nativeConnection,pcmBudget,notify,backendTransport);
            speculativePlayback->load(audio.native->reference(),d.at("capture").at("id"),d.at("capture").at("blob_sha256"),true,static_cast<double>(first)/hz,d);
        }
    }
    speculativeWindow=window;speculativePlayback->cache(window);
    if(speculativePlayback!=audio.native)speculativePlayback->tick();
}
void Workspace::mark(Audio& audio,std::optional<SecondsSpan> selection,OpenSource action){
    if(storageBlocked){open=true;return;}
    if(!audio.preparedSource||!audio.preparedSource->ready()||audio.duration<=0){notice="Choose a recording in the player first.";return;}
    const auto intent=handoff.begin(utf8(audio.current),selection?OpenSource::Selection:action,audio.displayPosition(),audio.duration,selection);
    open=true;audio.setPaused(true);stopTransport();incomingPlayback=audio.takeNativeForEditor();++generation;
    incomingPrefetched=selection&&speculativePlayback&&speculativePlayback->state().error.empty()&&incomingPlayback&&speculativePlayback!=incomingPlayback&&
        speculativePlayback->reference()==incomingPlayback->reference()&&
        !incomingPlayback->descriptor().is_null()&&speculativePlayback->descriptor().at("source_key")==incomingPlayback->descriptor().at("source_key")&&
        speculativeWindow.start==static_cast<Frame>(std::llround(selection->start*incomingPlayback->state().rate));
    if(incomingPrefetched){incomingPlayback->stop();incomingPlayback=std::move(speculativePlayback);}
    else if(speculativePlayback&&speculativePlayback!=incomingPlayback)speculativePlayback->stop();
    speculativePlayback.reset();
    if(incomingPlayback){
        const auto session=incomingPlayback->session();const auto hz=incomingPlayback->state().rate;
        const Frame first=static_cast<Frame>(std::llround((selection?selection->start:intent.cue)*hz));
        debuglog::write("editor.prefetch",std::string("kind=")+(incomingPrefetched?"selection":"player")+
            " start_hit="+std::to_string(session&&session->find(first)!=nullptr)+" pcm_bytes="+std::to_string(pcmBudget.used()));
    }
    const auto& source=*audio.preparedSource;
    pendingMark=PlayingSongMark{source.source,source.asset,source.timeline,source.native.rate,
        static_cast<Frame>(std::llround(intent.cue*static_cast<double>(source.native.rate))),intent.ticket};
    notice="Opening the playing song...";
    persist();
    if(!client||libraries.empty())connect();else submitMark();
}
void Workspace::submitMark(){
    if(!pendingMark||pendingMark->submitted||pendingMark->failed||!client||libraries.empty())return;
    if(incomingPlayback&&incomingPlayback->reference()==pendingMark->source.endpoint()){
        if(!incomingPlayback->state().error.empty()){pendingMark->failed=true;notice=incomingPlayback->state().error;}
        else if(!incomingPlayback->descriptor().is_null())finishMark(incomingPlayback->descriptor());
        return;
    }
    pendingMark->submitted=true;notice="Opening recording...";
    client->submit({"mark-prepared","GET",pendingMark->source.endpoint(),{{"mark",pendingMark->ticket}},generation,{}});
}
void Workspace::finishMark(const Json& match){
    if(!pendingMark)return;
    if(match.at("capture").at("id")!=pendingMark->source.capture||match.at("capture").at("blob_sha256")!=pendingMark->asset){
        pendingMark->failed=true;notice="Source identity changed. Your selection is retained.";return;
    }
    const SourceRef source{pendingMark->source.library,match.at("capture").at("id"),match.at("capture").at("timeline_id")};
    std::optional<ResolvedIntent> resolved;
    try{resolved=handoff.resolve(pendingMark->ticket,source,match.at("capture").at("timeline").at("frame_count"),match.at("capture").at("timeline").at("sample_rate"));}
    catch(const std::exception& e){pendingMark->failed=true;notice=e.what();return;}
    if(!resolved)return;
    preparedManifest=match;descriptorPath=pendingMark->source.endpoint();pendingMark.reset();library=source.library;
    openCapture(match.at("capture"),resolved->selection,
        !resolved->selection&&resolved->intent.action==OpenSource::Cue?std::optional<Frame>(resolved->cue):std::nullopt);
    notice=resolved->selection?"Selection opened in sample editor.":"Song opened in sample editor.";
}
void Workspace::stopTransport(bool rewind){const auto cursor=transport.cursor;if(nativePlayback)nativePlayback->pause(true);auditionSubmitted=0;transport.stop();if(!rewind)transport.cursor=cursor;}
void Workspace::selectAudioEndpoint(std::string path){
    closeNativeSession();preparedManifest=nullptr;descriptorPath=std::move(path);
    detailPath.clear();detailBins.clear();contextManifest=nullptr;contextPath.clear();contextBins.clear();overviewBins.clear();overviewDue={};++waveformRevision;
}
std::optional<Span> Workspace::audioCoverage()const{
    try{
        if(!capture.is_object()||!preparedManifest.is_object()||descriptorPath!=audioEndpoint())return {};
        if(preparedManifest.at("capture").at("id")!=capture.at("id")||preparedManifest.at("timeline_id")!=capture.at("timeline_id")||
           preparedManifest.at("capture").at("blob_sha256")!=capture.at("blob_sha256")||
           prepared::integer(preparedManifest.at("sample_rate"))!=rate||prepared::integer(preparedManifest.at("frame_count"))!=editor.total||
           prepared::integer(preparedManifest.at("channels"))!=prepared::integer(capture.at("timeline").at("channels"))||
           preparedManifest.at("sample_format")!=capture.at("timeline").at("sample_format"))return {};
        const prepared::NativeTimeline clock{prepared::integer(preparedManifest.at("sample_rate")),
            prepared::integer(preparedManifest.at("channels")),prepared::integer(preparedManifest.at("frame_count")),
            prepared::sampleType(preparedManifest.at("sample_format").get<std::string>())};
        clock.validate();
        const auto coverage=preparedManifest.value("coverage",Json{{"start_frame",0},{"end_frame",editor.total}});
        Span span{prepared::integer(coverage.at("start_frame")),prepared::integer(coverage.at("end_frame"))};
        if(span.start<0||span.end>editor.total||span.end<=span.start)return {};
        return span;
    }catch(const std::exception&){return {};}
}
bool Workspace::audioReady()const{
    const auto expected=audioCoverage();
    if(!expected||!nativePlayback||!nativePlayback->session()||nativePlayback->reference()!=descriptorPath||
       nativePlayback->state().rate!=rate||nativePlayback->state().frames!=editor.total)return false;
    try{
        const auto& loaded=nativePlayback->descriptor();
        if(!loaded.is_object()||loaded.at("source_key")!=preparedManifest.at("source_key")||
           loaded.at("timeline_id")!=preparedManifest.at("timeline_id")||
           loaded.at("capture").at("id")!=capture.at("id")||loaded.at("capture").at("blob_sha256")!=capture.at("blob_sha256")||
           loaded.at("sample_rate")!=preparedManifest.at("sample_rate")||loaded.at("frame_count")!=preparedManifest.at("frame_count")||
           loaded.at("channels")!=preparedManifest.at("channels")||loaded.at("sample_format")!=preparedManifest.at("sample_format"))return false;
        const auto span=loaded.value("coverage",Json{{"start_frame",0},{"end_frame",editor.total}});
        return prepared::integer(span.at("start_frame"))==expected->start&&prepared::integer(span.at("end_frame"))==expected->end;
    }catch(const std::exception&){return false;}
}
Span Workspace::monitorRange()const{
    const auto coverage=audioCoverage();
    if(!coverage)throw std::runtime_error("Audio is not ready for the active source.");
    Span result{std::max(transport.range.start,coverage->start),std::min(transport.range.end,coverage->end)};
    if(result.end<=result.start)throw std::runtime_error("Selection is outside the preserved audio span.");
    return result;
}
void Workspace::closeNativeSession(){
    stopTransport(false);
    std::exception_ptr closingError;
    try{if(nativePlayback&&nativePlayback!=incomingPlayback)nativePlayback->stop();}
    catch(...){closingError=std::current_exception();}
    nativeSession.reset();nativePlayback.reset();sharedPlayerSession=false;
    if(closingError)std::rethrow_exception(closingError);
}
void Workspace::resetNativeSession(){
    closeNativeSession();
    const auto incomingMatches=[&]{
        if(!incomingPlayback||incomingPlayback->reference()!=audioEndpoint()||!incomingPlayback->descriptor().is_object()||
           !incomingPlayback->session()||!incomingPlayback->state().error.empty())return false;
        try{
            const auto& incoming=incomingPlayback->descriptor();
            for(const char* field:{"source_key","timeline_id","sample_rate","frame_count","channels","sample_format"})
                if(incoming.at(field)!=preparedManifest.at(field))return false;
            if(incoming.at("capture").at("id")!=capture.at("id")||
               incoming.at("capture").at("blob_sha256")!=capture.at("blob_sha256"))return false;
            const auto coverage=audioCoverage();
            const auto span=incoming.value("coverage",Json{{"start_frame",0},{"end_frame",editor.total}});
            return coverage&&prepared::integer(span.at("start_frame"))==coverage->start&&
                prepared::integer(span.at("end_frame"))==coverage->end;
        }catch(const std::exception&){return false;}
    };
    if(incomingMatches()){
        nativePlayback=std::move(incomingPlayback);sharedPlayerSession=!incomingPrefetched;incomingPrefetched=false;
    }else{
        if(incomingPlayback)incomingPlayback->stop();incomingPlayback.reset();
        nativePlayback=std::make_shared<NativePlayback>(connection,pcmBudget,notify,backendTransport);
        nativePlayback->load(audioEndpoint(),capture.at("id"),capture.at("blob_sha256"),true,static_cast<double>(editor.span.start)/rate,preparedManifest);
    }
    nativeSession=nativePlayback->session();
}
void Workspace::beginAudition(Audio& audio,BoundaryCheck check,std::optional<Frame> cue,bool paused){
    if(capture.is_null())return;
    if(!client)connect();
    if(!selectionDefined&&transport.scope!=PlaybackScope::Recording){notice="Choose or create a sample first.";return;}
    if(descriptorPath!=audioEndpoint()){
        pendingAudition=AuditionRequest{audioEndpoint(),editor.span,check,cue,paused};
        loadDetails();
        return;
    }
    if(!audioReady()){stopTransport(false);notice="Audio is not ready for this source. Your draft is retained; try Play when loading finishes.";return;}
    try{
    audio.setPaused(true);stopTransport();auditionChunks=0;transport.boundary=check;auditionSelection=editor.span;
    transport.range=transport.bounds(editor.span,editor.total);transport.range=monitorRange();
    transport.cursor=std::clamp(cue.value_or(transport.range.start),transport.range.start,transport.range.end-1);
    transport.state=paused?PlaybackState::Paused:PlaybackState::Loading;
    if(nativePlayback){nativePlayback->start(transport.range,transport.cursor,transport.effectiveLoop(),paused);nativePlayback->gain(previewGain);nativeSession=nativePlayback->session();}
    }catch(const std::exception& error){stopTransport();transport.state=PlaybackState::Error;notice=error.what();debuglog::write("editor.transport.error",notice);}
}
void Workspace::toggleTransport(Audio& audio){
    if(!audioReady()){
        if(pendingAudition){pendingAudition.reset();notice="Playback request cancelled.";return;}
        if(capture.is_object()){
            pendingAudition=AuditionRequest{audioEndpoint(),editor.span,BoundaryCheck::None,transport.cursor,false};
            notice="Waiting for this audio. Your draft is available.";
            if(descriptorPath!=audioEndpoint()||(connectionAttempted&&preparedManifest.is_null()&&!connectionReady))loadDetails();
        }
        return;
    }
    pendingAudition.reset();
    if(transport.state==PlaybackState::Playing||transport.state==PlaybackState::Buffering){if(nativePlayback)nativePlayback->pause(true);transport.cursor=nativePlayback?nativePlayback->state().cursor:transport.cursor;transport.state=PlaybackState::Paused;}
    else if(transport.state==PlaybackState::Paused){audio.setPaused(true);if(nativePlayback)nativePlayback->pause(false);transport.state=PlaybackState::Playing;}
    else if(transport.state!=PlaybackState::Loading){
        const auto span=transport.bounds(editor.span,editor.total);
        const auto cursor=transport.cursor>=span.start&&transport.cursor<span.end?transport.cursor:span.start;
        beginAudition(audio,BoundaryCheck::None,cursor);
    }
}
void Workspace::seekTransport(Audio& audio,Frame frame){
    if(editor.total<=0)return;
    const auto span=transport.bounds(editor.span,editor.total);
    frame=std::clamp(frame,span.start,span.end-1);
    if(transport.engaged())beginAudition(audio,transport.boundary,frame,transport.state==PlaybackState::Paused);
    else{transport.range=span;transport.cursor=frame;}
}
void Workspace::playbackOverlay(){
    const auto bounds=ImPlot::GetPlotLimits();auto draw=ImPlot::GetPlotDrawList();
    ImPlot::PushPlotClipRect();
    if(transport.engaged()&&auditionSelection==editor.span&&transport.range!=editor.span){
        draw->AddRectFilled(ImPlot::PlotToPixels(static_cast<double>(transport.range.start),bounds.Y.Max),ImPlot::PlotToPixels(static_cast<double>(transport.range.end),bounds.Y.Min),IM_COL32(100,155,235,18));
    }
    const auto first=ImPlot::PlotToPixels(static_cast<double>(editor.span.start),bounds.Y.Max),last=ImPlot::PlotToPixels(static_cast<double>(editor.span.end),bounds.Y.Min);
    if(selectionDefined)draw->AddRectFilled(first,last,IM_COL32(70,210,158,28));
    const auto marker=ImPlot::PlotToPixels(static_cast<double>(transport.cursor),0);
    const auto pos=ImPlot::GetPlotPos(),size=ImPlot::GetPlotSize();
    draw->AddLine({marker.x,pos.y},{marker.x,pos.y+size.y},IM_COL32(245,245,245,255),2);
    ImPlot::PopPlotClipRect();
}
bool Workspace::current(const Request& request)const{
    const auto& tag=request.tag;
    if(tag!="capabilities"&&tag!="libraries"&&tag!="command"&&tag!="native-save-hash"&&tag!="collections"&&request.generation!=generation)return false;
    if(tag=="mark-prepared"&&(!pendingMark||request.body.at("mark")!=pendingMark->ticket))return false;
    if(tag=="collections"&&request.path!=endpoint(library)+"/collections")return false;
    if(tag=="browse"&&request.path!=browsePath)return false;
    if((tag=="capture"||tag=="source-analysis")&&request.path!=descriptorPath)return false;
    if(tag=="context-descriptor")return audioCoverage().has_value()&&request.path==endpoint(sourceLibrary)+"/captures/"+capture.at("id").get<std::string>()+"/audio";
    if(tag=="source-waveform"&&request.body.value("context",false))return !contextManifest.is_null()&&(request.body.value("overview",false)||request.path==contextPath)&&request.body.at("source_key")==contextManifest.at("source_key");
    if(tag=="source-waveform"&&(preparedManifest.is_null()||request.body.at("source_key")!=preparedManifest.at("source_key")))return false;
    return tag!="source-waveform"||request.body.value("overview",false)||request.path==detailPath;
}
void Workspace::process(){
    if(!client)return;
    for(auto& reply:client->collect()){
        const auto& tag=reply.request.tag;
        try{
        if(!current(reply.request))continue;
        if(reply.request.localWork&&(reply.status!=200||!reply.error.empty())){
            reply.request.localWork={};
            client->submit(std::move(reply.request));continue;
        }
        if(tag=="command"||tag=="native-save-hash")for(auto& entry:pending)
            if(entry.at("command").at("request_id")==reply.request.body.at("request_id"))entry["sending"]=false;
        if(!reply.error.empty()&&tag=="source-waveform"&&reply.request.body.value("overview",false)){
            (reply.request.body.value("context",false)?contextManifest:preparedManifest).erase("waveform");overviewBins.clear();overviewDue=std::chrono::steady_clock::now()+std::chrono::seconds(1);
        }
        if(!reply.error.empty()&&(tag=="context-descriptor"||(tag=="source-waveform"&&reply.request.body.value("context",false))))contextPath.clear();
        if(!reply.error.empty()){if(pendingMark&&(tag=="mark-prepared"||tag=="libraries"||tag=="capabilities"))pendingMark->failed=true;notice=reply.error;if(reply.status==409){notice="Conflict: local draft retained. Reload the saved sample or Fork before saving. "+notice;if(tag=="command")for(auto& row:pending)if(row.at("command").at("request_id")==reply.request.body.at("request_id")){row["conflict"]=true;if(row.contains("source"))sampleLibrary.conflict(SourceRef::parse(row.at("source")),row.at("draft_id"),row.at("command").at("request_id"));}persist();}continue;}
        if(tag=="native-save-hash"){
            auto row=std::find_if(pending.begin(),pending.end(),[&](const auto& entry){return entry.at("command").at("request_id")==reply.request.body.at("request_id");});
            if(row==pending.end())continue;
            const auto source=SourceRef::parse(row->at("source"));
            (*row)["command"]=sampleLibrary.fingerprintSave(source,row->at("draft_id"),reply.request.body.at("request_id"),reply.body.at("sha256"),reply.body);
            (*row)["stage"]="upload";persist();sendPending(*row,reply.request.upload);notice="Saving sample audio...";
        }else if(tag=="capabilities"){
            if(reply.body.value("protocol",0)!=3||!reply.body.value("indexed_source",false))throw std::runtime_error("Indexed audio requires backend protocol 3.");
            const auto marker=stateio::evaluationState(directory);
            readOnly=reply.body.value("read_only",true)||(!marker.is_null()&&!marker.value("native_state",false));
            nativeSave=reply.body.value("native_save",false);supportedOperations.clear();
            for(const auto& operation:reply.body.value("operations",Json::array()))supportedOperations.insert(operation.get<std::string>());
            get("libraries","/v1/libraries");
        }else if(tag=="libraries"){
            libraries=reply.body;connectionReady=true;notice="Connected";
            if(library.empty()&&!libraries.empty())library=libraries[0].at("id");
            browse();
            if(pendingMark)submitMark();
            else if(!capture.is_null()){loadDetails();fetchSourceRegions();}
            if(!readOnly&&nativeSave)for(auto row=pending.begin();row!=pending.end();){
                auto& entry=*row;entry["sending"]=false;
                if(entry.value("conflict",false)||entry.at("command").at("operation")!="region.save"||!entry.at("command").contains("source_key")){++row;continue;}
                if(entry.at("command").at("pcm_sha256")==""){
                    sampleLibrary.cancelUnsentSave(SourceRef::parse(entry.at("source")),entry.at("draft_id"),entry.at("command").at("request_id"));
                    row=pending.erase(row);notice="Unsent save discarded after reconnect; your draft is retained.";
                }else{sendPending(entry);++row;}
            }
        }else if(tag=="browse"){items=reply.body.at("items");browseTotal=reply.body.at("total");}
        else if(tag=="sourceRegions"){
            if(reply.body.at("source")!=sourceRef().json()||reply.body.at("offset")!=sourceRegionOffset)continue;
            sourceRegions=reply.body.at("items");sourceRegionTotal=reply.body.at("total");
        }
        else if(tag=="collectionMember")items.push_back(reply.body);
        else if(tag=="reloadRegion"){
            if(activeDraft.empty())continue;
            const auto& r=reply.body;auto value=draftValue();value.span={r.at("span").at("start_frame"),r.at("span").at("end_frame")};value.attributes["name"]=r.at("name");value.attributes["kind"]=r.at("kind");
            sampleLibrary.reloadSaved(sourceRef(),activeDraft,r,value);activateDraft(activeDraft);fetchSourceRegions();persist();
        }
        else if(tag=="context-descriptor"){
            if(reply.body.at("timeline_id")!=preparedManifest.at("timeline_id")||reply.body.at("sample_rate")!=preparedManifest.at("sample_rate")||reply.body.at("frame_count")!=preparedManifest.at("frame_count")) {notice="Original waveform context has a different source clock.";continue;}
            contextManifest=reply.body;loadDetails();
        }
        else if(tag=="collections")collections=reply.body.at("items");
        else if(tag=="source-waveform"){
            const auto& context=reply.request.body;
            const bool full=context.at("overview");
            auto& bins=full?overviewBins:context.value("context",false)?contextBins:detailBins;
            const Frame channels=context.at("channels"),step=context.at("frames_per_bin");
            if(channels<1||channels>32||step<=0||reply.pcm.size()%(static_cast<size_t>(channels)*2)!=0)
                throw std::runtime_error("Prepared waveform reply has invalid channel or bin dimensions.");
            const auto binCount=reply.pcm.size()/(static_cast<size_t>(channels)*2);
            const Frame firstBin=prepared::integer(context.at("start_bin"));
            if(binCount>8192||firstBin<0||firstBin>editor.total/step||
               binCount>static_cast<uint64_t>((INT64_MAX-firstBin*step)/step))
                throw std::runtime_error("Prepared waveform frame offset overflows the source clock.");
            // Validate and build new peaks without discarding the last good
            // waveform if one reply is malformed or allocation fails.
            std::vector<PeakBin> staged;staged.reserve(binCount);
            Json nextOverview;if(full)nextOverview=context;
            Frame at=firstBin*step;
            for(size_t i=0;i<reply.pcm.size();i+=static_cast<size_t>(channels)*2){
                double low=reply.pcm[i],high=reply.pcm[i+1],rightLow=low,rightHigh=high;
                if(channels==2){rightLow=reply.pcm[i+2];rightHigh=reply.pcm[i+3];}
                else for(Frame c=1;c<channels;++c){low=std::min(low,static_cast<double>(reply.pcm[i+c*2]));high=std::max(high,static_cast<double>(reply.pcm[i+c*2+1]));rightLow=low;rightHigh=high;}
                if(!std::isfinite(low)||!std::isfinite(high)||!std::isfinite(rightLow)||!std::isfinite(rightHigh)||
                   low>high||rightLow>rightHigh)throw std::runtime_error("Prepared waveform has invalid extrema.");
                staged.push_back({at,std::min(editor.total,at+step),low,high,rightLow,rightHigh});at+=step;
            }
            if(full)overview.swap(nextOverview);
            bins.swap(staged);++waveformRevision;
        }
        else if(tag=="timing"){
            timing=reply.body;anchors.clear();onsets.clear();gridId.clear();gridRevision=0;
            for(const auto& result:timing.value("results",Json::array())){
                const auto content=result.value("result",result);
                for(const auto& f:content.value("onsets",Json::array()))onsets.push_back(f.get<Frame>());
                for(const auto& a:content.value("selected_anchors",Json::array()))anchors.push_back(a);
            }
            for(const auto& proposal:timing.value("proposals",Json::array())){
                const auto& body=proposal.at("proposal");
                if(body.contains("onsets")){onsets.clear();for(const auto& f:body.at("onsets"))onsets.push_back(f.get<Frame>());}
                if(body.contains("anchors")){anchors.clear();for(const auto& a:body.at("anchors"))anchors.push_back(a);}
            }
            for(const auto& grid:timing.value("grids",Json::array())){anchors.clear();for(const auto& a:grid.at("anchors"))anchors.push_back(a);gridId=grid.at("id");gridRevision=grid.at("revision");}
            beats.clear();for(const auto& a:anchors)beats.push_back(a.at("frame").get<Frame>());
            selectedAnchor=0;
        }else if(tag=="mark-prepared"){
            if(reply.status!=200){pendingMark->failed=true;notice="Recording is unavailable. Your selection is retained.";continue;}
            finishMark(reply.body);
        }else if(tag=="capture"){
            if(reply.status!=200){notice="Recording is unavailable.";continue;}
            preparedManifest=reply.body;descriptorPath=reply.request.path;
            if(capture.is_null()||capture.at("id")!=reply.body.at("capture").at("id")||capture.at("timeline_id")!=reply.body.at("timeline_id")){
                openCapture(reply.body.at("capture"));
            }else{
                capture=reply.body.at("capture");rate=preparedManifest.at("sample_rate");transport.rate=rate;
                closeNativeSession();detailPath.clear();
                const auto saved=reply.body.value("region",Json());
                const auto pinned=activeDraft.empty()?std::optional<RegionRef>{}:sampleLibrary.draft(sourceRef(),activeDraft).region;
                if(!saved.is_null()&&(!pinned||pinned->id!=saved.at("id").get<std::string>()||pinned->revision!=saved.at("revision").get<int>()))chooseRegion(saved);
                else loadDetails();
            }
        }else if(tag=="source-analysis"){
            if(preparedManifest.is_null()||reply.body.at("source_key")!=preparedManifest.at("source_key")||reply.body.at("timeline_id")!=preparedManifest.at("timeline_id"))continue;
            if(reply.body.contains("waveform")){preparedManifest["waveform"]=reply.body.at("waveform");loadOverview();}
        }else if(tag=="sampleMetadata"){
            if(reply.request.body!=draftSnapshot()){notice="Metadata response retained on server; newer local edits preserved.";continue;}
            const bool clean=!activeDraft.empty()&&!sampleLibrary.draft(sourceRef(),activeDraft).dirty();
            metadata=reply.body;metadataTarget=metadata.at("target_id");metadataTargetRevision=metadata.at("target_revision");metadataRevision=metadata.at("revision");metadataFields(metadata.at("effective"));
            stash();if(clean){auto& d=sampleLibrary.draft(sourceRef(),activeDraft);d.baseline=d.value;}
        }else if(tag=="export"){
            const auto& v=reply.body.at("variant");const auto filename=v.at("id").get<std::string>()+fs::path(v.at("location").get<std::string>()).extension().string();
            client->submit({"artifact","GET",reply.body.at("download_url"),{{"expected_sha256",v.at("audio_sha256")}},generation,directory/"exports"/filename});
        }else if(tag=="job"){
            const auto state=reply.body.at("state").get<std::string>();
            if(state=="succeeded"){analysisJob.clear();notice="Analysis ready: estimates are proposals.";loadDetails(true);if(editedFacets.empty()&&!metadataTarget.empty())get("sampleMetadata",endpoint(library)+"/metadata/"+metadataTarget+"?revision="+std::to_string(metadataTargetRevision));}
            else if(state=="failed"||state=="cancelled"){analysisJob.clear();notice="Analysis "+state+": "+reply.body.value("error",std::string{});}
            else jobDue=std::chrono::steady_clock::now()+std::chrono::seconds(1);
        }else if(tag=="artifact")notice="Exported: "+reply.body.at("path").get<std::string>();
        else if(tag=="command"){
            if(reply.request.body.at("operation")=="region.save"){
                const auto request=reply.request.body.at("request_id").get<std::string>();
                auto row=std::find_if(pending.begin(),pending.end(),[&](const auto& p){return p.at("command").at("request_id")==request;});
                if(row==pending.end())continue;
                stash();const auto source=SourceRef::parse(row->at("source"));const auto id=row->at("draft_id").get<std::string>();
                if(sampleLibrary.acknowledge(source,id,request,reply.body.at("region"))){
                    auto& d=sampleLibrary.draft(source,id);
                    const bool current=!capture.is_null()&&sourceRef()==source&&activeDraft==id;
                    if(current){
                        region=reply.body.at("region");editor.dirty=d.dirty();
                        if(reply.body.contains("metadata")&&!d.dirty()){
                            metadata=reply.body.at("metadata").at("metadata");metadataTarget=region.at("id");metadataTargetRevision=region.at("revision");metadataRevision=metadata.at("revision");
                            stash();d.baseline=d.value;
                        }
                        notice=d.dirty()?"Saved submitted revision; newer edits retained.":"Sample saved.";fetchSourceRegions();loadDetails();
                    }
                }
                pending.erase(row);persist();continue;
            }
            const auto id=reply.request.body.at("request_id");
            bool unchanged=false;for(const auto& row:pending)if(row.at("command").at("request_id")==id)unchanged=row.value("draft",Json())==draftSnapshot();
            pending.erase(std::remove_if(pending.begin(),pending.end(),[&](const auto& row){return row.at("command").at("request_id")==id;}),pending.end());
            if(reply.request.generation==generation && reply.request.path==endpoint(library)+"/commands"){
                notice="Saved";
                if(reply.body.contains("job_id")){analysisJob=reply.body.at("job_id");get("job",endpoint(library)+"/jobs/"+analysisJob);notice="Analysis queued; editing remains available.";}
                if(reply.request.body.at("operation")=="classify" || reply.request.body.at("operation")=="grid.edit" || reply.request.body.at("operation")=="grid.create")loadDetails(true);
                if(unchanged && reply.request.body.at("operation")=="metadata.write")get("sampleMetadata",endpoint(library)+"/metadata/"+metadataTarget+"?revision="+std::to_string(metadataTargetRevision));
                browse();
            }
            persist();
        }
        }catch(const std::exception& e){
            // One malformed response must not drop unrelated completed
            // commands, saves or descriptors collected in the same batch.
            notice="Backend "+tag+" reply rejected: "+e.what();
            debuglog::write("editor.reply.error",notice);
        }
    }
}
void Workspace::tick(Audio& audio){
    try{
        if(storageBlocked)return;
        const auto previousState=transport.state;
        if(open&&audio.nativeMode&&!audio.nativeEditing&&audio.loaded){
            auto parent=audio.takeNativeForEditor();
            if(!nativePlayback)incomingPlayback=std::move(parent);
            else if(nativePlayback!=parent)parent->stop();
        }
        if(open&&audio.loaded&&!audio.paused)audio.setPaused(true);
        if(open && !connectionAttempted){connect();if(!capture.is_null()&&!pendingMark)loadDetails();}
        if(open&&pendingMark&&incomingPlayback)incomingPlayback->tick();
        process();
        if(pendingAudition){
            if(!open||capture.is_null()||pendingAudition->endpoint!=audioEndpoint()||pendingAudition->selection!=editor.span)
                pendingAudition.reset();
            else if(audioReady()&&nativePlayback->state().loaded){
                const auto request=*pendingAudition;
                pendingAudition.reset();
                beginAudition(audio,request.boundary,request.cue,request.paused);
            }
        }
        if(open&&pendingMark)submitMark();
        if(!open&&transport.engaged())stopTransport();
        if(open&&nativePlayback){
            if(const auto coverage=audioCoverage()){
                const Span selected{std::max(editor.span.start,coverage->start),std::min(editor.span.end,coverage->end)};
                if(selected.end>selected.start)nativePlayback->cache(selected);
            }
            nativePlayback->tick();nativeSession=nativePlayback->session();
            const auto& state=nativePlayback->state();auditionChunks=state.transfers;
            if(!state.error.empty()){notice=state.error;transport.state=PlaybackState::Error;}
            else if(transport.engaged()){
                transport.cursor=state.cursor;auditionSubmitted=state.submitted;
                transport.state=state.finished?PlaybackState::Stopped:state.paused?PlaybackState::Paused:state.buffering?PlaybackState::Buffering:PlaybackState::Playing;
            }
        }
        const bool dragging=ImGui::GetCurrentContext()&&ImGui::IsMouseDown(0);
        if(open&&!capture.is_null()&&!pendingMark&&connectionReady&&!dragging){
            if(transport.engaged()&&editor.span!=auditionSelection&&transport.scope!=PlaybackScope::Recording)
                beginAudition(audio,transport.boundary,{},transport.state==PlaybackState::Paused);
            else if(descriptorPath!=audioEndpoint())
                loadDetails();
            if(!transport.engaged()&&!pendingAudition){
                transport.range=transport.bounds(editor.span,editor.total);
                transport.cursor=std::clamp(transport.cursor,transport.range.start,transport.range.end-1);
            }
        }
        if(transport.follow&&animating()){
            const auto width=viewportEnd-viewportStart;
            if(transport.cursor<viewportStart||transport.cursor>viewportEnd){viewportStart=static_cast<double>(std::max<Frame>(0,transport.cursor-static_cast<Frame>(width*.1)));viewportEnd=std::min(static_cast<double>(editor.total),viewportStart+width);fit=true;detailDue=std::chrono::steady_clock::now();}
        }
        if(previousState!=transport.state&&notify)notify();
        const auto now=std::chrono::steady_clock::now();
        if(open&&client&&audioCoverage()&&overviewDue!=std::chrono::steady_clock::time_point{}&&now>=overviewDue){
            overviewDue=now+std::chrono::seconds(1);if(preparedManifest.value("access_mode",std::string{})=="frozen")get("context-descriptor",endpoint(sourceLibrary)+"/captures/"+capture.at("id").get<std::string>()+"/audio");else get("source-analysis",descriptorPath);
        }
        if(!analysisJob.empty()&&now>=jobDue){jobDue=now+std::chrono::seconds(1);get("job",endpoint(library)+"/jobs/"+analysisJob);}
        if(detailDue!=std::chrono::steady_clock::time_point{} && now>=detailDue){detailDue={};loadDetails();}
        if(draftDirty && now>=persistDue)persist();
    }catch(const std::exception& e){notice=e.what();}
}
void Workspace::waveform(Audio& audio,const std::function<void(const char*,bool)>& observe){
    if(capture.is_null())return;
    if(ImPlot::BeginPlot("Overview",ImVec2(-1,95),ImPlotFlags_NoLegend|ImPlotFlags_NoMenus)){
        ImPlot::SetupAxes(nullptr,nullptr,ImPlotAxisFlags_NoTickLabels,ImPlotAxisFlags_NoDecorations);
        ImPlot::SetupAxesLimits(0,static_cast<double>(editor.total),-1,1,ImGuiCond_Always);
        if(!overviewBins.empty()){
            std::vector<double>x,lo,hi;
            for(const auto& bin:overviewBins){x.push_back(static_cast<double>(bin.start));lo.push_back(std::min(bin.lmin,bin.rmin));hi.push_back(std::max(bin.lmax,bin.rmax));}
            ImPlot::PlotShaded("Recording",x.data(),lo.data(),hi.data(),static_cast<int>(x.size()));
        }
        double a=static_cast<double>(editor.span.start),b=static_cast<double>(editor.span.end);
        if(selectionDefined&&ImPlot::DragLineX(91,&a,ImVec4(.2f,.9f,.6f,1),2)){editor.beginGesture();editor.change({static_cast<Frame>(std::llround(a)),editor.span.end});}
        if(selectionDefined&&ImPlot::DragLineX(92,&b,ImVec4(1,.7f,.2f,1),2)){editor.beginGesture();editor.change({editor.span.start,static_cast<Frame>(std::llround(b))});}
        if(ImPlot::IsPlotHovered()&&ImGui::IsMouseDoubleClicked(0)){const auto frame=ImPlot::GetPlotMousePos().x;viewportStart=std::max(0.,frame-rate*2);viewportEnd=std::min(static_cast<double>(editor.total),frame+rate*2);fit=true;detailDue=std::chrono::steady_clock::now();}
        playbackOverlay();
        ImPlot::EndPlot();
    }
    observe("sample-waveform-overview",false);
    const auto previousMode=amplitude.mode;const auto previousGain=amplitude.gain;
    const auto modeButton=[&](const char* label,const char* id,AmplitudeMode mode){
        if(amplitude.mode==mode)ImGui::PushStyleColor(ImGuiCol_Button,ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        const bool clicked=ImGui::Button(label);observe(id,clicked);
        if(amplitude.mode==mode)ImGui::PopStyleColor();
        return clicked;
    };
    ImGui::TextUnformatted("Display");ImGui::SameLine();
    if(modeButton("Actual level","sample-amplitude-actual",AmplitudeMode::Actual)){amplitude.actual();fitAmplitudeNow=false;}ImGui::SameLine();
    if(modeButton("Fit visible","sample-amplitude-fit",AmplitudeMode::Visible)){amplitude.mode=AmplitudeMode::Visible;fitAmplitudeNow=true;}ImGui::SameLine();
    if(modeButton("Manual","sample-amplitude-manual",AmplitudeMode::Manual)){amplitude.mode=AmplitudeMode::Manual;fitAmplitudeNow=false;}ImGui::SameLine();
    const bool fitNow=ImGui::Button("Fit now");observe("sample-amplitude-fit-now",fitNow);
    if(fitNow){amplitude.mode=AmplitudeMode::Manual;fitAmplitudeNow=true;}ImGui::SameLine();
    ImGui::Text("%.2fx / %+.1f dB",amplitude.gain,amplitude.db());
    ImGui::SameLine();ImGui::TextDisabled(!detailBins.empty()?"Native detail":viewportEnd-viewportStart>rate*60?"Overview - zoom for detail":"Loading detailed waveform...");
    const float height=std::max(180.f,ImGui::GetContentRegionAvail().y-360);
    const auto rulerPos=ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##amplitude-ruler",{44,height});observe("sample-amplitude-ruler",false);
    if(ImGui::IsItemActivated())rulerInitial=amplitude.gain;
    if(ImGui::IsItemActive() && ImGui::IsMouseDragging(0)){amplitude.drag(rulerInitial,-ImGui::GetMouseDragDelta(0).y);fitAmplitudeNow=false;}
    if(ImGui::IsItemHovered()){
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        ImGui::SetTooltip("Display amplitude only; ruler labels are dBFS\nDrag up to enlarge, down to shrink\nDouble-click: actual level");
        if(ImGui::IsMouseDoubleClicked(0)){amplitude.actual();fitAmplitudeNow=false;}
    }
    ImGui::SameLine(0,0);
    if(preparedManifest.is_object()&&preparedManifest.at("channels").get<int>()>2)ImGui::TextDisabled("All native channels: linked minimum / maximum bounds");
    if(ImPlot::BeginPlot("Native detail",ImVec2(-1,height),ImPlotFlags_NoLegend|ImPlotFlags_NoMenus)){
        ImPlot::SetupAxes("Time","L / R",ImPlotAxisFlags_None,ImPlotAxisFlags_NoTickLabels);
        ImPlot::SetupAxisFormat(ImAxis_X1,timeLabel,&rate);
        ImPlot::SetupAxisLimits(ImAxis_Y1,-2.1,2.1,ImGuiCond_Always);
        if(fit){ImPlot::SetupAxisLimits(ImAxis_X1,viewportStart,viewportEnd,ImGuiCond_Always);fit=false;}
        const auto limits=ImPlot::GetPlotLimits();
        const double left=std::clamp(limits.X.Min,0.,static_cast<double>(editor.total-1)),right=std::clamp(limits.X.Max,left+1,static_cast<double>(editor.total));
        const auto range=waveformRange(left,right,editor.total);
        if(range!=waveformRange(viewportStart,viewportEnd,editor.total))detailDue=std::chrono::steady_clock::now()+std::chrono::milliseconds(180);
        viewportStart=left;viewportEnd=right;
        const auto first=range.start,end=range.end;
        const auto budget=static_cast<size_t>(std::clamp(ImPlot::GetPlotSize().x,64.f,8192.f));
        const auto now=std::chrono::steady_clock::now();
        const bool settled=detailDue==std::chrono::steady_clock::time_point{} || now>=detailDue;
        const bool changed=envelopeRevision!=waveformRevision || envelopeStart!=first || envelopeEnd!=end || envelopeBudget!=budget;
        if(changed && (settled || envelope.x.empty() || fitAmplitudeNow)){
            const bool frozen=preparedManifest.is_object()&&preparedManifest.value("access_mode",std::string{})=="frozen";
            auto bins=frozen||waveformCovers(detailBins,first,end)||overviewBins.empty()?detailBins:overviewBins;
            if(frozen){
                const auto coverage=preparedManifest.at("coverage");const Frame a=coverage.at("start_frame"),b=coverage.at("end_frame");
                const bool contextReady=(first>=a||waveformCovers(contextBins,first,std::min(end,a)))&&
                    (end<=b||waveformCovers(contextBins,std::max(first,b),end));
                bins=waveformWithContext(bins,contextReady||overviewBins.empty()?contextBins:overviewBins,a,b);
            }
            envelope.fromOverview(bins,first,end);
            envelopeRevision=waveformRevision;envelopeStart=first;envelopeEnd=end;envelopeBudget=budget;++envelopeBuilds;projectedGain=-1;
            if(amplitude.mode==AmplitudeMode::Visible && !envelope.x.empty())amplitude.fit(envelope.peak,true);
        }
        if(fitAmplitudeNow && !envelope.x.empty()){
            amplitude.fit(envelope.peak,amplitude.mode==AmplitudeMode::Visible);fitAmplitudeNow=false;
        }
        if(projectedGain!=amplitude.gain){envelope.project(amplitude,displayEnvelope);projectedGain=amplitude.gain;}
        plotStereo("Detail",displayEnvelope.x,displayEnvelope.lmin,displayEnvelope.lmax,displayEnvelope.rmin,displayEnvelope.rmax,displayEnvelope.individual);
        // Draw a channel-aware amplitude ruler outside the plot's horizontal pan/zoom area.
        auto draw=ImGui::GetWindowDrawList();draw->AddRectFilled(rulerPos,{rulerPos.x+42,rulerPos.y+height},IM_COL32(29,34,38,255));
        for(const bool rightChannel:{false,true}){
            const auto zero=ImPlot::PlotToPixels(left,rightChannel?-1.:1.);
            draw->AddText({rulerPos.x+3,zero.y-8},IM_COL32(195,200,205,255),rightChannel?"R":"L");
            for(const double position:{-.8,-.4,.4,.8}){
                const auto pixel=ImPlot::PlotToPixels(left,(rightChannel?-1.:1.)+position);
                const auto level=std::abs(position)/(.9*amplitude.gain);char text[24]{};std::snprintf(text,sizeof(text),"%.0f",20*std::log10(level));
                draw->AddText({rulerPos.x+17,pixel.y-7},IM_COL32(165,175,185,255),text);
            }
        }
        for(const auto frame:beats)if(frame>=left&&frame<=right){double x=static_cast<double>(frame);ImPlot::DragLineX(static_cast<int>(frame%100000000)+100,&x,ImVec4(.4f,.5f,.7f,.35f),1,ImPlotDragToolFlags_NoInputs);}
        double a=static_cast<double>(editor.span.start),b=static_cast<double>(editor.span.end);
        const auto snapped=[&](double value){
            Frame f=static_cast<Frame>(std::llround(value));
            if(ImGui::GetIO().KeyAlt||snapMode==0)return f;
            if(snapMode==4&&nativeSession){
                std::vector<Frame> crossings;
                for(Frame frame=std::max<Frame>(0,f-200);frame<std::min(editor.total-1,f+200);++frame){
                    const auto a=nativeSession->find(frame),b=nativeSession->find(frame+1);
                    if(a&&b&&a->pcm->sample(frame-a->pcm->start(),0)*b->pcm->sample(frame+1-b->pcm->start(),0)<=0)crossings.push_back(frame);
                }
                return editor.snap(f,crossings,200);
            }
            if(snapMode==3){std::vector<Frame> divisions;for(size_t i=1;i<beats.size();++i)for(Frame n=0;n<4;++n)divisions.push_back(beats[i-1]+(beats[i]-beats[i-1])*n/4);return editor.snap(f,divisions,static_cast<Frame>((right-left)*.02));}
            return editor.snap(f,snapMode==1?onsets:beats,static_cast<Frame>((right-left)*.02));
        };
        bool heldIn=false,heldOut=false,hoverIn=false,hoverOut=false;
        if(selectionDefined&&ImPlot::DragLineX(1,&a,ImVec4(.2f,1,.6f,1),3,0,nullptr,&hoverIn,&heldIn)){editor.beginGesture();editor.change({snapped(a),editor.span.end});}
        if(selectionDefined&&ImPlot::DragLineX(2,&b,ImVec4(1,.7f,.2f,1),3,0,nullptr,&hoverOut,&heldOut)){editor.beginGesture();editor.change({editor.span.start,snapped(b)});}
        if(heldIn||heldOut)boundaryHeld=true;
        const auto drag=ImGui::GetMouseDragDelta(0);
        if(ImPlot::IsPlotHovered()&&ImGui::IsMouseReleased(0)&&!boundaryHeld&&!hoverIn&&!hoverOut&&drag.x*drag.x+drag.y*drag.y<9)seekTransport(audio,static_cast<Frame>(std::llround(ImPlot::GetPlotMousePos().x)));
        if(ImGui::IsMouseReleased(0))boundaryHeld=false;
        playbackOverlay();
        ImPlot::EndPlot();
    }
    observe("sample-waveform-detail",false);
    if(previousMode!=amplitude.mode || previousGain!=amplitude.gain){draftDirty=true;persistDue=std::chrono::steady_clock::now()+std::chrono::milliseconds(200);}
}
void Workspace::draw(Audio& audio,const std::function<void(const char*,bool)>& observe){
    if(!open)return;
    const auto size=ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos({0,0});ImGui::SetNextWindowSize(size);
    if(!ImGui::Begin("Sampling",&open,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoSavedSettings)){ImGui::End();return;}
    const auto button=[&](const char* label,const char* id){bool pressed=ImGui::Button(label);observe(id,pressed);return pressed;};
    if(storageBlocked){
        ImGui::TextWrapped("Sample workspace state could not be read: %s. The file has been preserved. Restore sample-workspaces.json from its .bak copy or repair it, then Retry.",storageError.c_str());
        if(ImGui::Button("Retry reading workspace")){try{restore();storageBlocked=false;storageError.clear();}catch(const std::exception& e){storageError=e.what();}}
        if(ImGui::Button("Return to player"))open=false;
        ImGui::End();return;
    }
    ImGuiErrorRecoveryState drawState;
    ImGui::ErrorRecoveryStoreState(&drawState);
    try {
        if(readOnly)ImGui::TextDisabled("Read-only trial: edits are not saved.");
        else if(evaluationTrial)ImGui::TextDisabled("Trial saves stay in this evaluation library.");
        if(button("Return to song","sample-return"))returnToPlayer();
        ImGui::SameLine();if(button("Mark playing song","sample-mark"))mark(audio);
        ImGui::SameLine();if(button("Connection","sample-connection"))ImGui::OpenPopup("Backend connection");
        ImGui::SameLine();ImGui::TextUnformatted(notice.c_str());
        if(ImGui::BeginPopup("Backend connection")){input("Server URL",serverUrl);input("Token file",tokenFile);if(ImGui::Button("Connect")){connect();ImGui::CloseCurrentPopup();}ImGui::EndPopup();}
        if(!client || libraries.empty()){ImGui::TextWrapped("Prappy starts the local Workstation backend automatically. If startup failed, retry or inspect Connection.");if(button("Retry connection","sample-connect"))connect();}
        if(button("Songs in editor","sample-workspaces"))ImGui::OpenPopup("Editor songs");
        if(ImGui::BeginPopup("Editor songs")){
            for(const auto& [source,ws]:sampleLibrary.all()){
                if(!ws.view.contains("capture"))continue;
                const auto item=ws.view.at("capture");
                const auto label=item.at("recording").value("title",source.capture)+"##"+source.library+source.capture+source.timeline;
                const bool hit=ImGui::Selectable(label.c_str(),!capture.is_null()&&sourceRef()==source);observe(("sample-workspace-"+source.capture).c_str(),hit);
                if(hit){persist();library=source.library;openCapture(item);ImGui::CloseCurrentPopup();break;}
            }
            ImGui::EndPopup();
        }
        std::string libraryLabel="Choose library";for(const auto& lib:libraries)if(lib.at("id")==library)libraryLabel=lib.at("name");
        if(ImGui::BeginCombo("Library",libraryLabel.c_str())){for(const auto& lib:libraries){auto id=lib.at("id").get<std::string>();if(ImGui::Selectable((lib.at("name").get<std::string>()+"##"+id).c_str(),id==library)){persist();library=id;++generation;activeDraft.clear();capture=nullptr;region=nullptr;items=Json::array();browse();}}ImGui::EndCombo();}
        const bool sidebar=size.x>=780;
        if(sidebar){ImGui::BeginChild("Sample browser",{250,0},ImGuiChildFlags_Borders);}
        if(!capture.is_null()){
            ImGui::TextWrapped("Samples from this song");
            ImGui::BeginChild("Source samples",{0,190},ImGuiChildFlags_Borders);
            Json rows=sourceRegions;const auto& ws=sampleLibrary.at(sourceRef());
            for(const auto& [id,d]:ws.drafts){
                if(d.region)rows.erase(std::remove_if(rows.begin(),rows.end(),[&](const auto& r){return r.at("id")==d.region->id;}),rows.end());
                rows.push_back({{"id",id},{"local",id},{"name",d.value.attributes.value("name",std::string("Sample"))},
                    {"span",{{"start_frame",d.value.span.start},{"end_frame",d.value.span.end}}},
                    {"state",d.saving?(d.saving->conflict?"Conflict":"Saving / pending"):d.dirty()?(readOnly?"Trial draft (not saved)":"Draft saved locally"):"Saved"}});
            }
            std::sort(rows.begin(),rows.end(),[](const auto& a,const auto& b){return std::make_tuple(a.at("span").at("start_frame").template get<Frame>(),a.at("id").template get<std::string>())<std::make_tuple(b.at("span").at("start_frame").template get<Frame>(),b.at("id").template get<std::string>());});
            size_t i=0;
            for(const auto& row:rows){
                const auto label=row.at("name").get<std::string>()+" ("+row.value("state",std::string("Saved"))+")##source-"+row.at("id").get<std::string>();
                const bool hit=ImGui::Selectable(label.c_str(),row.value("local",std::string{})==activeDraft);observe(("sample-source-item-"+std::to_string(i++)).c_str(),hit);
                if(hit){stash();if(row.contains("local")){transport.scope=PlaybackScope::Selection;activateDraft(row.at("local"));}else chooseRegion(row);break;}
            }
            if(rows.empty())ImGui::TextWrapped("No samples yet. Select a passage or create a sample at the cue.");
            ImGui::EndChild();
            if(sourceRegionOffset&&ImGui::Button("Earlier samples"))fetchSourceRegions(sourceRegionOffset>=100?sourceRegionOffset-100:0);
            if(sourceRegionOffset+sourceRegions.size()<sourceRegionTotal&&ImGui::Button("More samples"))fetchSourceRegions(sourceRegionOffset+100);
            if(button("New sample at cue","sample-new")){const auto start=std::clamp<Frame>(transport.cursor,0,std::max<Frame>(0,editor.total-std::min<Frame>(rate*4,editor.total)));newDraft({start,std::min(editor.total,start+rate*4)},true);}
            if(!activeDraft.empty()&&!sampleLibrary.draft(sourceRef(),activeDraft).region&&!sampleLibrary.draft(sourceRef(),activeDraft).saving){
                if(button("Discard this draft","sample-discard")){sampleLibrary.discard(sourceRef(),activeDraft);activeDraft.clear();selectionDefined=false;region=nullptr;persist();}
            }
            ImGui::Separator();
        }
        const char* tabs[]={"Recordings","Samples","Collections"};
        if(ImGui::Combo("Browse",&tab,tabs,3)){browseOffset=0;browse();draftDirty=true;}
        if(input("Search",libraryQuery)){browseOffset=0;browse();draftDirty=true;}
        if(ImGui::TreeNode("Metadata filter")){input("Facet",facet);input("Contains",facetValue);if(ImGui::Button("Apply filter")){browseOffset=0;browse();draftDirty=true;}ImGui::TreePop();}
        if(ImGui::Button("Refresh"))browse();
        if(tab!=2){ImGui::Text("%zu of %zu",items.size(),browseTotal);if(browseOffset>0 && ImGui::Button("Previous page")){browseOffset=browseOffset>=100?browseOffset-100:0;browse();}if(browseOffset+items.size()<browseTotal && ImGui::Button("Next page")){browseOffset+=100;browse();}}
        size_t itemIndex=0;
        for(const auto& item:items){
            const std::string id=item.at("id");std::string label=item.value("name",item.contains("recording")?item.at("recording").value("title",id):id);
            if(item.contains("metadata"))label=item.at("metadata").at("effective").value("title",label);
            const bool chosen=ImGui::Selectable((label+"##"+id).c_str());observe(("sample-item-"+std::to_string(itemIndex++)).c_str(),chosen);
            if(chosen){
                handoff.cancel();pendingMark.reset();persist();stopTransport();
                if(tab==0){++generation;region=nullptr;selectAudioEndpoint(endpoint(library)+"/captures/"+id+"/audio");get("capture",descriptorPath);}
                else if(tab==1){transport.scope=PlaybackScope::Selection;++generation;region=item;selectAudioEndpoint(endpoint(library)+"/regions/"+item.at("id").get<std::string>()+"/revisions/"+std::to_string(item.at("revision").get<int>())+"/audio");get("capture",descriptorPath);}
                else{const auto members=item.at("members");items=Json::array();tab=1;for(const auto& member:members)get("collectionMember",endpoint(library)+"/entities/"+member.at("region").at("id").get<std::string>()+"?revision="+std::to_string(member.at("region").at("revision").get<int>()));break;}
            }
        }
        if(sidebar){ImGui::EndChild();ImGui::SameLine();ImGui::BeginChild("Sample editing",{0,0});}
        if(pendingMark){
            ImGui::TextWrapped("%s",notice.c_str());
            if(pendingMark->failed){
                if(ImGui::Button("Retry opening playing song")){pendingMark->failed=false;pendingMark->submitted=false;if(libraries.empty())connect();else submitMark();}
                if(ImGui::Button("Return to previous draft")){handoff.cancel();pendingMark.reset();notice="Previous draft restored.";loadDetails();persist();}
            }
        }else if(!capture.is_null()){
            ImGui::TextWrapped("%s",capture.at("recording").value("title","Recording").c_str());
            if(button("Play recording","sample-listen")){transport.scope=PlaybackScope::Recording;beginAudition(audio,BoundaryCheck::None,transport.cursor);}
            ImGui::SameLine();if(!readOnly&&button("Classify / detect beats","sample-classify")){Json payload={{"capture_id",capture.at("id")},{"timeline_id",capture.at("timeline_id")},{"start_frame",std::max<Frame>(0,editor.span.start-rate*10)},{"end_frame",std::min(editor.total,editor.span.end+rate*10)}};if(!region.is_null()){payload["target_id"]=region.at("id");payload["target_revision"]=region.at("revision");}command("classify",payload);}
            if(!selectionDefined)ImGui::TextWrapped("No sample selected. Create a sample at the cue or select a passage on the player waveform.");
            ImGui::BeginDisabled(!selectionDefined);
            const bool zoomSelection=button("Zoom to selection (F)","sample-fit");
            if(ImGui::IsItemHovered())ImGui::SetTooltip("Fill the time view with the selected sample and 10%% padding on each side. Display only.");
            if(zoomSelection||(ImGui::Shortcut(ImGuiKey_F)&&!ImGui::GetIO().WantTextInput)){
                const auto margin=std::max<Frame>(100,(editor.span.end-editor.span.start)/10);
                viewportStart=static_cast<double>(std::max<Frame>(0,editor.span.start-margin));
                viewportEnd=static_cast<double>(std::min(editor.total,editor.span.end+margin));
                fit=true;detailDue=std::chrono::steady_clock::now();
            }
            ImGui::EndDisabled();
            waveform(audio,observe);if(!ImGui::IsMouseDown(0))editor.endGesture();
            ImGui::BeginDisabled(!selectionDefined);
            Span edited=editor.span;ImGui::SetNextItemWidth(150);ImGui::InputScalar("In",ImGuiDataType_S64,&edited.start);observe("sample-in",ImGui::IsItemEdited());ImGui::SameLine();ImGui::SetNextItemWidth(150);ImGui::InputScalar("Out (exclusive)",ImGuiDataType_S64,&edited.end);observe("sample-out",ImGui::IsItemEdited());editor.change(edited);
            ImGui::Text("Length: %lld frames / %.6f seconds",static_cast<long long>(editor.span.end-editor.span.start),static_cast<double>(editor.span.end-editor.span.start)/rate);
            if(button("In -1","sample-in-minus"))editor.change({editor.span.start-1,editor.span.end});ImGui::SameLine();if(button("In +1","sample-in-plus"))editor.change({editor.span.start+1,editor.span.end});ImGui::SameLine();
            if(button("Out -1","sample-out-minus"))editor.change({editor.span.start,editor.span.end-1});ImGui::SameLine();if(button("Out +1","sample-out-plus"))editor.change({editor.span.start,editor.span.end+1});ImGui::SameLine();
            if(button("Undo","sample-undo"))editor.undo();ImGui::SameLine();if(button("Redo","sample-redo"))editor.redo();ImGui::SameLine();
            if(ImGui::Shortcut(ImGuiMod_Ctrl|ImGuiKey_Z))editor.undo();if(ImGui::Shortcut(ImGuiMod_Ctrl|ImGuiKey_Y))editor.redo();
            ImGui::SetNextItemWidth(160);const char* modes[]={"Snap off","Onsets","Beats","Sixteenth notes","Zero crossing"};ImGui::Combo("Snap",&snapMode,modes,5);ImGui::SameLine();ImGui::TextDisabled("Alt bypasses snap");
            const auto chooseScope=[&](const char* label,const char* id,PlaybackScope value){
                const bool selected=transport.scope==value;if(selected)ImGui::PushStyleColor(ImGuiCol_Button,ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                const bool clicked=button(label,id);if(selected)ImGui::PopStyleColor();
                if(clicked){const bool active=transport.engaged(),paused=transport.state==PlaybackState::Paused;const auto cursor=transport.cursor;stopTransport();transport.scope=value;transport.range=transport.bounds(editor.span,editor.total);transport.cursor=value==PlaybackScope::Recording?std::clamp(cursor,transport.range.start,transport.range.end-1):transport.range.start;if(active)beginAudition(audio,BoundaryCheck::None,transport.cursor,paused);draftDirty=true;}
            };
            chooseScope("Selection","sample-scope-selection",PlaybackScope::Selection);ImGui::SameLine();
            chooseScope("Context","sample-scope-context",PlaybackScope::Context);ImGui::SameLine();
            chooseScope("Recording","sample-scope-recording",PlaybackScope::Recording);ImGui::SameLine();
            const bool loopChanged=ImGui::Checkbox("Loop",&transport.loop);
            if(loopChanged){
                if(transport.engaged()){
                    if(transport.state==PlaybackState::Loading)beginAudition(audio,transport.boundary,transport.cursor,transport.state==PlaybackState::Paused);
                    else{if(nativePlayback)nativePlayback->loop(transport.effectiveLoop());}
                }
                draftDirty=true;
            }observe("sample-loop",loopChanged);ImGui::SameLine();
            const bool followChanged=ImGui::Checkbox("Follow playhead",&transport.follow);if(followChanged)draftDirty=true;observe("sample-follow",followChanged);
            const char* playLabel=transport.state==PlaybackState::Paused?"Resume":transport.state==PlaybackState::Loading?"Loading...":animating()?"Pause":"Play";
            if(button(playLabel,"sample-play"))toggleTransport(audio);ImGui::SameLine();
            if(button("Stop","sample-stop")){stopTransport();transport.range=transport.bounds(editor.span,editor.total);transport.cursor=transport.range.start;}ImGui::SameLine();
            if(button("Hear start","sample-start"))beginAudition(audio,BoundaryCheck::Start);ImGui::SameLine();
            if(button("Hear end","sample-end"))beginAudition(audio,BoundaryCheck::End);ImGui::SameLine();
            ImGui::SetNextItemWidth(100);if(ImGui::SliderFloat("Preview gain",&previewGain,0,1))if(nativePlayback)nativePlayback->gain(previewGain);
            ImGui::Text("%s %s%s | %.3f / %.3f s | source %.3f s",transport.status(),transport.label(),transport.effectiveLoop()?" (Loop)":"",static_cast<double>(transport.cursor-transport.range.start)/rate,static_cast<double>(transport.range.end-transport.range.start)/rate,static_cast<double>(transport.cursor)/rate);
            if(transport.engaged()&&editor.span!=auditionSelection)ImGui::TextDisabled("Boundary edits apply to audition on release");
            if(ImGui::Shortcut(ImGuiKey_Space)&&!ImGui::GetIO().WantTextInput)toggleTransport(audio);
            if(input("Sample name",regionName))draftDirty=true;observe("sample-name",ImGui::IsItemEdited());
            const char* kinds[]={"groove","one_shot","pitched_articulation","ensemble_phrase","sustain","texture","transition","unknown"};
            if(ImGui::BeginCombo("Kind",kind.c_str())){for(const char* value:kinds)if(ImGui::Selectable(value,kind==value)){kind=value;draftDirty=true;}ImGui::EndCombo();}
            if(!readOnly){
            if(button("Save sample","sample-save")){
                Json payload={{"capture_id",capture.at("id")},{"timeline_id",capture.at("timeline_id")},{"name",regionName},{"kind",kind},{"span",{{"start_frame",editor.span.start},{"end_frame",editor.span.end}}},{"facts",humanFacts(true)}};
                if(!region.is_null()){payload["id"]=region.at("id");payload["expected"]=region.at("revision");}
                command("region.save",payload);
            }
            ImGui::SameLine();if(button("Save as new sample","sample-fork")){newDraft(editor.span,true);notice="Independent sample draft";}
            ImGui::SameLine();if(button("Reload saved","sample-reload")&&!region.is_null()){discardConflicts();get("reloadRegion",endpoint(library)+"/entities/"+region.at("id").get<std::string>());}
            ImGui::SameLine();if(button("Export sample","sample-export")&&connectionReady&&!region.is_null())client->submit({"export","POST",endpoint(library)+"/regions/"+region.at("id").get<std::string>()+"/exports/"+std::to_string(region.at("revision").get<int>()),Json::object(),generation,{}});
            if(!region.is_null()){
                if(ImGui::BeginCombo("Add to collection","Choose collection")){for(const auto& col:collections){if(ImGui::Selectable(col.at("name").get<std::string>().c_str()))command("collection.add",{{"id",col.at("id")},{"expected",col.at("revision")},{"region",{{"id",region.at("id")},{"revision",region.at("revision")}}}});}ImGui::EndCombo();}
            }
            if(ImGui::TreeNode("New collection")){input("Collection name",collectionName);if(ImGui::Button("Create collection"))command("collection.create",{{"name",collectionName}});ImGui::TreePop();}
            }
            if(ImGui::TreeNode("Recording / sample metadata")){
                ImGui::TextWrapped("Human corrections are separate from imported tags and machine proposals.");
                if(ImGui::Button("Edit recording metadata"))get("sampleMetadata",endpoint(library)+"/metadata/"+capture.at("recording_id").get<std::string>());
                if(!region.is_null()){ImGui::SameLine();if(ImGui::Button("Edit sample metadata"))get("sampleMetadata",endpoint(library)+"/metadata/"+region.at("id").get<std::string>()+"?revision="+std::to_string(region.at("revision").get<int>()));}
                ImGui::Text("Editing: %s",metadataTarget.empty()?"New sample":metadataTarget.starts_with("rec_")?"Recording":"Saved sample revision");
                for(auto it=fields.begin();it!=fields.end();++it){auto text=it.value().get<std::string>();if(input(it.key().c_str(),text)){it.value()=text;editedFacets.insert(it.key());draftDirty=true;persistDue=std::chrono::steady_clock::now()+std::chrono::milliseconds(300);}}
                if(metadataTarget.empty())ImGui::TextDisabled("Save the sample to attach its metadata, or select Edit recording metadata.");
                if(!readOnly&&ImGui::Button("Save metadata corrections")&&!metadataTarget.empty())command("metadata.write",{{"target_id",metadataTarget},{"target_revision",metadataTargetRevision},{"expected",metadataRevision},{"facts",humanFacts()}});
                if(ImGui::TreeNode("Evidence")){ImGui::TextWrapped("%s",metadata.dump(2).c_str());ImGui::TreePop();}
                ImGui::TreePop();
            }
            if(!readOnly&&ImGui::TreeNode("Beat grid corrections")){
                if(!anchors.empty()){
                    selectedAnchor=std::clamp(selectedAnchor,0,static_cast<int>(anchors.size()-1));ImGui::InputInt("Beat index",&selectedAnchor);selectedAnchor=std::clamp(selectedAnchor,0,static_cast<int>(anchors.size()-1));
                    Frame frame=anchors[static_cast<size_t>(selectedAnchor)].at("frame");if(ImGui::InputScalar("Beat frame",ImGuiDataType_S64,&frame))anchors[static_cast<size_t>(selectedAnchor)]["frame"]=std::clamp<Frame>(frame,0,editor.total-1);
                    bool down=anchors[static_cast<size_t>(selectedAnchor)].value("downbeat",false);if(ImGui::Checkbox("Downbeat",&down))anchors[static_cast<size_t>(selectedAnchor)]["downbeat"]=down;
                    if(ImGui::Button("Delete beat"))anchors.erase(anchors.begin()+selectedAnchor);
                }
                if(ImGui::Button("Insert beat at In"))anchors.push_back({{"frame",editor.span.start},{"origin","human"},{"downbeat",false}});
                if(ImGui::Button("Save corrected grid")){
                    std::sort(anchors.begin(),anchors.end(),[](const auto&a,const auto&b){return a.at("frame").template get<Frame>()<b.at("frame").template get<Frame>();});
                    Json values=Json::array();for(auto a:anchors){a["origin"]="human";values.push_back(a);}
                    if(gridId.empty())command("grid.create",{{"capture_id",capture.at("id")},{"timeline_id",capture.at("timeline_id")},{"anchors",values}});
                    else{Json operations=Json::array();for(const auto& a:timing.at("grids").back().at("anchors"))operations.push_back({{"op","delete"},{"anchor_id",a.at("id")}});for(const auto& a:values)operations.push_back({{"op","insert"},{"anchor",a}});command("grid.edit",{{"id",gridId},{"expected",gridRevision},{"operations",operations}});}
                }
                ImGui::TextWrapped("%s",timing.is_null()?"Timing not loaded":timing.value("coverage",Json::object()).dump().c_str());ImGui::TreePop();
            }
            ImGui::EndDisabled();
            if(editor.span!=persistedSpan){draftDirty=true;persistDue=std::chrono::steady_clock::now()+(ImGui::IsMouseDown(0)?std::chrono::milliseconds(250):std::chrono::milliseconds(0));}
        }else ImGui::TextWrapped("Choose a recording, reopen a sample, or mark the song currently playing.");
        if(sidebar)ImGui::EndChild();
        if(!pending.empty()&&!readOnly){ImGui::Separator();ImGui::Text("%zu pending command(s) retained locally",pending.size());if(button("Retry pending","sample-retry")&&connectionReady)for(auto& entry:pending)if(!entry.value("conflict",false)&&!entry.value("sending",false))sendPending(entry);ImGui::SameLine();if(ImGui::Button("Discard unsaved metadata commands")){pending.erase(std::remove_if(pending.begin(),pending.end(),[](const auto& row){return !row.contains("source");}),pending.end());persist();}}
    }catch(const std::exception& e){
        notice=e.what();debuglog::write("editor.draw.error",notice);
        // ImGui explicitly supports stack recovery after a C++ exception.
        // Recover this draw only; ordinary UI assertions remain enabled.
        auto& io=ImGui::GetIO();const bool assertions=io.ConfigErrorRecoveryEnableAssert;
        io.ConfigErrorRecoveryEnableAssert=false;
        ImGui::ErrorRecoveryTryToRecoverState(&drawState);
        io.ConfigErrorRecoveryEnableAssert=assertions;
    }
    ImGui::End();
}
}
