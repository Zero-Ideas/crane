#pragma once
// The window chrome shared by the Crane desktop and the launcher (ARCHITECTURE.md, "UI contract"): a borderless
// window whose title bar is stock ImGui's main menu bar, with a Crane menu and drawn minimize, maximize and close
// controls, plus hit testing so the bar drags the window and the edges resize it. Stock ImGui only, no custom style.
#include <imgui.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
namespace crane::chrome {
namespace ui=ImGui;
// The launcher's exit code when Crane opened it from Settings > Features and the user applied a module change:
// Crane restarts itself so it starts with exactly the new module list.
inline constexpr int RestartCrane=75;
// The launcher's exit code when the user chose Uninstall from Settings > Features: Crane closes, and a helper the
// launcher started removes Crane once nothing of it is running.
inline constexpr int UninstallCrane=76;
struct Frame {
    SDL_Window* window=nullptr;
    bool custom=false,fullscreen=false,closeRequested=false;
    int dragLeft=0,dragRight=0,barHeight=0;   // the strip between them is the drag area

    // Drops the OS title bar when the platform supports hit testing. Otherwise the OS title bar stays.
    void attach(SDL_Window* w){
        window=w;
        custom=w&&SDL_SetWindowHitTest(w,hitTest,this)&&SDL_SetWindowBordered(w,false);
        if(!custom&&w)SDL_SetWindowHitTest(w,nullptr,nullptr);
    }
    void toggleFullscreen(){
        if(!window)return;
        if(SDL_SetWindowFullscreen(window,!fullscreen))fullscreen=!fullscreen;
    }
    void maximize(){
        if(!window)return;
        if(fullscreen)SDL_SetWindowFullscreen(window,false);
        else if(SDL_GetWindowFlags(window)&SDL_WINDOW_MAXIMIZED)SDL_RestoreWindow(window);
        else SDL_MaximizeWindow(window);
    }
    SDL_HitTestResult hit(const SDL_Point& p) const {
        if(!window||fullscreen)return SDL_HITTEST_NORMAL;
        if(!(SDL_GetWindowFlags(window)&SDL_WINDOW_MAXIMIZED)){
            int width,height;SDL_GetWindowSize(window,&width,&height);
            int edge=std::max(4,barHeight/6);
            bool left=p.x<edge,right=p.x>=width-edge;
            if(p.y<edge)return left?SDL_HITTEST_RESIZE_TOPLEFT:right?SDL_HITTEST_RESIZE_TOPRIGHT:SDL_HITTEST_RESIZE_TOP;
            if(p.y>=height-edge)return left?SDL_HITTEST_RESIZE_BOTTOMLEFT:right?SDL_HITTEST_RESIZE_BOTTOMRIGHT:SDL_HITTEST_RESIZE_BOTTOM;
            if(left)return SDL_HITTEST_RESIZE_LEFT;
            if(right)return SDL_HITTEST_RESIZE_RIGHT;
        }
        if(p.y<barHeight&&p.x>=dragLeft&&p.x<dragRight)return SDL_HITTEST_DRAGGABLE;
        return SDL_HITTEST_NORMAL;
    }
    static SDL_HitTestResult SDLCALL hitTest(SDL_Window*,const SDL_Point* p,void* self){
        return self?static_cast<Frame*>(self)->hit(*p):SDL_HITTEST_NORMAL;
    }

    // The title bar. Call it first in every frame, before any other window. `label` is shown after the menu.
    // Sets closeRequested when the close control is used; the caller decides what closing means.
    void draw(const char* label=nullptr){
        if(!custom)return;
        ui::PushStyleColor(ImGuiCol_MenuBarBg,ui::GetStyleColorVec4(ImGuiCol_TitleBgActive));
        bool visible=ui::BeginMainMenuBar();
        ui::PopStyleColor();
        if(!visible)return;
        float em=ui::GetFontSize(),width=roundf(em*2.4f);
        bool restore=fullscreen||(SDL_GetWindowFlags(window)&SDL_WINDOW_MAXIMIZED);
        if(ui::BeginMenu("Crane")){
            if(ui::MenuItem("Minimize"))SDL_MinimizeWindow(window);
            if(ui::MenuItem(restore?"Restore":"Maximize"))maximize();
            if(ui::MenuItem("Fullscreen","F11",fullscreen))toggleFullscreen();
            ui::Separator();
            if(ui::MenuItem("Close"))closeRequested=true;
            ui::EndMenu();
        }
        if(label)ui::TextUnformatted(label);
        dragLeft=int(ui::GetCursorScreenPos().x);
        dragRight=int(ui::GetWindowWidth()-width*3);
        barHeight=int(ui::GetWindowHeight());
        auto* dl=ui::GetWindowDrawList();
        auto color=ui::GetColorU32(ImGuiCol_Text);
        for(int i=0;i<3;++i){
            ui::SetCursorScreenPos({dragRight+i*width,ui::GetWindowPos().y});
            ui::PushID(i);
            bool clicked=ui::InvisibleButton("caption",{width,float(barHeight)});
            auto p=ui::GetItemRectMin();
            if(ui::IsItemHovered()||ui::IsItemActive())
                dl->AddRectFilled(p,ui::GetItemRectMax(),i==2?IM_COL32(165,34,42,255):ui::GetColorU32(ImGuiCol_ButtonHovered));
            float x=floorf(p.x+width/2),y=floorf(p.y+barHeight/2),r=roundf(em*.29f);
            if(i==0)dl->AddLine({x-r,y},{x+r,y},color);
            if(i==1){
                float d=restore?roundf(r*.55f):0;
                dl->AddRect({x-r,y-r+d},{x+r+1-d,y+r+1},color);
                if(restore){
                    dl->AddLine({x-r+d,y-r+d},{x-r+d,y-r},color);
                    dl->AddLine({x-r+d,y-r},{x+r,y-r},color);
                    dl->AddLine({x+r,y-r},{x+r,y+r-d},color);
                    dl->AddLine({x+r,y+r-d},{x+r-d,y+r-d},color);
                }
            }
            if(i==2){
                dl->AddLine({x-r,y-r},{x+r,y+r},color);
                dl->AddLine({x-r,y+r},{x+r,y-r},color);
            }
            if(clicked){
                if(i==0)SDL_MinimizeWindow(window);
                if(i==1)maximize();
                if(i==2)closeRequested=true;
            }
            ui::PopID();
        }
        ui::EndMainMenuBar();
    }
};
}
