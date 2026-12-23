bool showGroup=false,groupAsked=false;
Uint64 nextGroupPoll=0,groupRequest=0;
std::map<std::string,bool> chosen;
std::map<std::string,std::array<char,1024>> groupReplies;   // reply codes typed per waiting recipient
json groupSessions,groupProgress;
std::string groupError,groupDelivery;
json groupCall(const char* cmd,json params=json::object()){
    json request={{"v",Engine::protocol},{"command",cmd},{"request_id","desktop-"+std::to_string(++groupRequest)},{"params",params}};
    auto response=engine.handle(request);
    if(!response.at("ok").get<bool>()){
        groupError=response.at("error").at("message");return nullptr;
    }
    return response.at("result");
}
void groupPanel(){
    if(!crane::stillOpen("Send to multiple people",groupAsked)){showGroup=false;return;}
    if(!crane::beginPopup("Send to multiple people",&showGroup,46)){if(!showGroup)groupAsked=false;return;}
    if(SDL_GetTicks()>=nextGroupPoll){
        nextGroupPoll=SDL_GetTicks()+350;
        auto result=groupCall("group-list");
        if(result.is_object())groupSessions=result["sessions"];
        if(!groupDelivery.empty())groupProgress=groupCall("group-status",{{"delivery",groupDelivery}});
    }
    ui::TextWrapped("Create a separate code for each recipient. They join in the main Crane window and send a reply code back. On the same network the reply arrives by itself. You can close this while you wait; nothing is lost.");
    if(ui::Button("Create recipient code")){
        groupError.clear();nextGroupPoll=0;
        groupCall("group-host",{{"name",name},{"address",ip},{"broker",broker},{"ice",ice}});
    }
    json selected=json::array();
    for(auto& row:groupSessions){
        auto id=row.at("session").get<std::string>();
        auto phase=row.at("phase").get<std::string>();
        auto label=row.at("peer").get<std::string>();
        ui::PushID(id.c_str());ui::Separator();
        if(phase=="online"){
            ui::Checkbox("##send",&chosen[id]);ui::SameLine();
            if(chosen[id])selected.push_back(id);
        }
        ui::Text("%s   %s   %s",label.c_str(),phase.c_str(),id.substr(id.size()>7?id.size()-7:0).c_str());
        if(row.contains("code")){
            ui::SameLine();if(ui::Button("Copy code"))SDL_SetClipboardText(row.at("code").get_ref<const std::string&>().c_str());
        }
        if(phase=="waiting"&&row.contains("code")){
            auto& buf=groupReplies[id];
            ui::SetNextItemWidth(std::max(8*ui::GetFontSize(),ui::GetContentRegionAvail().x-14*ui::GetFontSize()));
            ui::InputTextWithHint("##reply","Their reply code",buf.data(),buf.size(),ImGuiInputTextFlags_Password);
            ui::SameLine();
            if(ui::Button("Paste")){if(auto* clip=SDL_GetClipboardText()){if(strlen(clip)<buf.size())snprintf(buf.data(),buf.size(),"%s",clip);SDL_free(clip);}}
            ui::SameLine();ui::BeginDisabled(!buf[0]);
            if(ui::Button("Continue")){
                groupError.clear();
                groupCall("group-answer",{{"session",id},{"code",std::string(buf.data())}});
                sodium_memzero(buf.data(),buf.size());nextGroupPoll=0;
            }
            ui::EndDisabled();
        }
        if(phase=="approval"){
            ui::SameLine();if(ui::Button("Approve"))groupCall("group-approve",{{"session",id},{"confirm",true}});
        }
        ui::SameLine();if(ui::Button("Disconnect")){groupCall("group-close",{{"session",id}});chosen.erase(id);groupReplies.erase(id);}
        if(row.at("error")!="")ui::TextWrapped("%s",row.at("error").get_ref<const std::string&>().c_str());
        ui::PopID();
    }
    ui::SeparatorText("Current file selection");
    ui::Text("%zu items for %zu recipients",picks.size(),selected.size());
    ui::BeginDisabled(selected.empty()||picks.empty()||(!groupDelivery.empty()&&(!groupProgress.is_object()||!groupProgress.value("finished",false))));
    if(ui::Button("Send selected files")){
        json paths=json::array();for(auto& p:picks)paths.push_back(utf8(p));
        auto sent=groupCall("group-offer",{{"sessions",selected},{"paths",paths}});
        if(sent.is_object()){
            groupDelivery=sent.at("delivery");groupProgress=json::object();
            groupError.clear();nextGroupPoll=0;
        }
    }
    ui::EndDisabled();
    if(groupProgress.is_object()&&groupProgress.contains("recipients"))for(auto& row:groupProgress["recipients"]){
        ui::PushID(&row);
        auto state=row.at("state").get<std::string>();
        ui::Text("%s   %s   %llu / %llu bytes",row.at("peer").get_ref<const std::string&>().c_str(),state.c_str(),
            row.at("done").get<unsigned long long>(),row.at("total").get<unsigned long long>());
        if(state=="queued"||state=="offered"||state=="active"){
            ui::SameLine();if(ui::Button("Cancel"))groupCall("group-cancel",{{"delivery",groupDelivery},{"session",row.at("session")}});
        }
        if(row.at("error")!="")ui::TextWrapped("%s",row.at("error").get_ref<const std::string&>().c_str());
        ui::PopID();
    }
    if(!groupError.empty())ui::TextWrapped("%s",groupError.c_str());
    if(!showGroup)groupAsked=false;
    ui::EndPopup();
}
