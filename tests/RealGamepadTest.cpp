// Optional host integration check. Never substitutes for a physical MiSTer test.
#include "input/VirtualGamepad.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <filesystem>
#include <iostream>
#include <thread>
#include <cstring>
#include <array>
#include <optional>
using namespace mistercast;
using namespace std::chrono_literals;
namespace {
struct SdlGuid { std::uint8_t data[16]; };

// Keep SDL optional for the test and for the application. The two runtimes
// have separate public ABIs, even where an exported name is the same.
struct SdlLibrary {
    void* handle;
    ~SdlLibrary() { if (handle) ::dlclose(handle); }
    template<class Function>
    Function get(const char* symbol) const { return reinterpret_cast<Function>(::dlsym(handle, symbol)); }
};

bool testSdl(unsigned version, VirtualGamepad* pad)
{
    const bool modern = version == 3;
    const SdlLibrary lib{::dlopen(modern ? "libSDL3.so.0" : "libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL)};
    if (!lib.handle) {
        std::cout << "SKIP SDL" << version << ": runtime unavailable\n";
        return true;
    }
    const auto add = lib.get<int(*)(const char*)>(modern ? "SDL_AddGamepadMapping" : "SDL_GameControllerAddMapping");
    const auto guidFromString = lib.get<SdlGuid(*)(const char*)>(modern ? "SDL_StringToGUID" : "SDL_JoystickGetGUIDFromString");
    const auto guidToString = lib.get<void(*)(SdlGuid, char*, int)>(modern ? "SDL_GUIDToString" : "SDL_JoystickGetGUIDString");
    const auto lookup = lib.get<char*(*)(SdlGuid)>(modern ? "SDL_GetGamepadMappingForGUID" : "SDL_GameControllerMappingForGUID");
    const auto free = lib.get<void(*)(void*)>("SDL_free");
    const auto quit = lib.get<void(*)()>("SDL_Quit");
    const auto init2 = lib.get<int(*)(unsigned)>("SDL_Init");
    const auto init3 = lib.get<bool(*)(unsigned)>("SDL_Init");
    if (!add || !guidFromString || !guidToString || !lookup || !free || !quit || !init2) return false;
    if (!(modern ? init3(0x2000) : init2(0x2000) == 0)) return false;
    struct SdlQuit { void (*function)(); ~SdlQuit() { function(); } } cleanup{quit};

    for (unsigned slot = 0; slot < 2; ++slot) {
        const auto guid = sdlGamepadGuid(slot);
        const auto sdlGuid = guidFromString(guid.c_str());
        for (bool analog : {false, true}) {
            if (add(sdlGamepadMapping(slot, analog).c_str()) < 0) return false;
            char* actual = lookup(sdlGuid);
            if (!actual) return false;
            const std::string mapping(actual);
            free(actual);
            if (mapping.find(gamepadName(slot)) == std::string::npos ||
                mapping.find("x:b3,y:b2,") == std::string::npos ||
                mapping.find(analog ? "righttrigger:a5," : "righttrigger:a3,") == std::string::npos) return false;
        }
    }
    if (!pad) {
        std::cout << "PASS SDL" << version << " mapping database accepts both slots and modes\n";
        return true;
    }

    std::optional<std::uint32_t> device;
    if (modern) {
        const auto devices = lib.get<std::uint32_t*(*)(int*)>("SDL_GetGamepads");
        const auto name = lib.get<const char*(*)(std::uint32_t)>("SDL_GetGamepadNameForID");
        if (!devices || !name) return false;
        int count = 0;
        auto* ids = devices(&count);
        for (int i = 0; ids && i < count; ++i)
            if (const auto* text = name(ids[i]); text && gamepadName(0) == text) device = ids[i];
        free(ids);
    } else {
        const auto count = lib.get<int(*)()>("SDL_NumJoysticks");
        const auto name = lib.get<const char*(*)(int)>("SDL_GameControllerNameForIndex");
        const auto isController = lib.get<int(*)(int)>("SDL_IsGameController");
        if (!count || !name || !isController) return false;
        for (int i = 0; i < count(); ++i)
            if (const auto* text = name(i); isController(i) && text && gamepadName(0) == text) device = i;
    }
    if (!device) return false;
    const auto guid3 = lib.get<SdlGuid(*)(std::uint32_t)>("SDL_GetJoystickGUIDForID");
    const auto guid2 = lib.get<SdlGuid(*)(int)>("SDL_JoystickGetDeviceGUID");
    if (!(modern ? guid3 != nullptr : guid2 != nullptr)) return false;
    char detected[33]{};
    guidToString(modern ? guid3(*device) : guid2(*device), detected, sizeof(detected));
    if (detected != sdlGamepadGuid(0)) return false;
    const auto open3 = lib.get<void*(*)(std::uint32_t)>("SDL_OpenGamepad");
    const auto open2 = lib.get<void*(*)(int)>("SDL_GameControllerOpen");
    const auto close = lib.get<void(*)(void*)>(modern ? "SDL_CloseGamepad" : "SDL_GameControllerClose");
    const auto update = lib.get<void(*)()>(modern ? "SDL_UpdateGamepads" : "SDL_GameControllerUpdate");
    const auto axis = lib.get<short(*)(void*, int)>(modern ? "SDL_GetGamepadAxis" : "SDL_GameControllerGetAxis");
    const auto button3 = lib.get<bool(*)(void*, int)>("SDL_GetGamepadButton");
    const auto button2 = lib.get<std::uint8_t(*)(void*, int)>("SDL_GameControllerGetButton");
    if (!(modern ? open3 && button3 : open2 && button2) || !close || !update || !axis) return false;
    void* controller = modern ? open3(*device) : open2(*device);
    if (!controller) return false;
    struct Close { void (*function)(void*); void* pointer; ~Close() { function(pointer); } } opened{close, controller};
    const auto button = [&](int index) { return modern ? button3(controller, index) : button2(controller, index) != 0; };
    const auto wait = [&](auto predicate) {
        const auto until = ControllerInput::Clock::now() + 1s;
        while (ControllerInput::Clock::now() < until) {
            update();
            if (predicate()) return true;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };
    using namespace controller_button;
    std::string error;
    if (!pad->update({West | DPadUp, {-128, 0, 127, 0}, {64, 192}}, error) ||
        !wait([&] { return button(2) && !button(3) && button(11) &&
            axis(controller, 0) < 0 && axis(controller, 2) > 0 &&
            axis(controller, 4) > 0 && axis(controller, 5) > axis(controller, 4); })) return false;
    if (!pad->update({North, {}, {}}, error) ||
        !wait([&] { return !button(2) && button(3) && !button(11) &&
            axis(controller, 4) == 0 && axis(controller, 5) == 0; })) return false;
    if (!pad->update({}, error)) return false;
    std::cout << "PASS SDL" << version << " gamepad recognition, GUID " << detected
              << ", West/North, hat, sticks and trigger release\n";
    return true;
}
}
int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "--sdl-mapping-only")
        return testSdl(2, nullptr) && testSdl(3, nullptr) ? 0 : 1;
    if (::access("/dev/uinput", W_OK) != 0) {
        std::cout << "SKIP kernel gamepad test: /dev/uinput: " << std::strerror(errno) << '\n';
        return 77;
    }
    VirtualGamepad pad;
    std::string error;
    if (!pad.create(0,true,"host-test",error)) { std::cerr << error << '\n'; return 1; }
    int fd=-1;
    const auto deadline=ControllerInput::Clock::now()+2s;
    std::filesystem::path node;
    while (fd<0 && ControllerInput::Clock::now()<deadline) {
        std::error_code ec;
        const auto dir=std::filesystem::path("/sys/devices/virtual/input")/pad.sysname();
        for (const auto& entry:std::filesystem::directory_iterator(dir,ec)) {
            if (entry.path().filename().string().starts_with("event")) {
                node=std::filesystem::path("/dev/input")/entry.path().filename();
                fd=::open(node.c_str(),O_RDONLY|O_NONBLOCK|O_CLOEXEC);
                break;
            }
        }
        if(fd<0)std::this_thread::sleep_for(10ms);
    }
    if(fd<0){std::cerr<<"Gamepad created, but evdev node inaccessible: "<<node<<'\n';return 1;}
    char name[128]{};
    input_id id{};
    input_absinfo axis{};
    if (::ioctl(fd,EVIOCGNAME(sizeof(name)),name)<0 ||
        ::ioctl(fd,EVIOCGID,&id)<0 || ::ioctl(fd,EVIOCGABS(ABS_X),&axis)<0 ||
        id.bustype!=BUS_VIRTUAL || id.vendor!=0 || id.product!=0 || axis.minimum!=-128 || axis.maximum!=127) return 1;
    for (auto code : {ABS_Z, ABS_RZ}) {
        if (::ioctl(fd,EVIOCGABS(code),&axis)<0 || axis.minimum!=0 ||
            axis.maximum!=255 || axis.value!=0) return 1;
    }
    std::cout<<"Actual evdev device: "<<node<<" name="<<name<<" bus="<<id.bustype<<" vendor="<<id.vendor<<" product="<<id.product<<'\n';
    std::array<unsigned char, (KEY_MAX+8)/8> keys{};
    if (::ioctl(fd,EVIOCGBIT(EV_KEY,keys.size()),keys.data())<0) return 1;
    auto advertised=[&](unsigned code){return keys[code/8] & (1u<<(code%8));};
    if(!advertised(BTN_TL2)||!advertised(BTN_TR2)||
        !advertised(BTN_THUMBL)||!advertised(BTN_THUMBR)||
        advertised(BTN_TRIGGER_HAPPY1)||advertised(BTN_TRIGGER_HAPPY2))return 1;
    if(!pad.update({0xc000,{}},error)||!pad.update({0x8000,{}},error)||
        !pad.update({},error))return 1;
    std::vector<std::pair<int,int>> clicks;
    const auto clickDeadline=ControllerInput::Clock::now()+2s;
    while(clicks.size()<4 && ControllerInput::Clock::now()<clickDeadline) {
        input_event e[32];const auto n=::read(fd,e,sizeof(e));
        for(ssize_t i=0;i<n/static_cast<ssize_t>(sizeof(input_event));++i)
            if(e[i].type==EV_KEY && (e[i].code==BTN_THUMBL||e[i].code==BTN_THUMBR))
                clicks.emplace_back(e[i].code,e[i].value);
        if(n<0)std::this_thread::sleep_for(10ms);
    }
    if(clicks!=std::vector<std::pair<int,int>>{{BTN_THUMBL,1},{BTN_THUMBR,1},
        {BTN_THUMBL,0},{BTN_THUMBR,0}})return 1;
    const auto eventDeadline=ControllerInput::Clock::now()+2s;
    if(!pad.update({0x3030,{-128,127,-1,1},{73,209}},error) || !pad.update({},error))return 1;
    bool press=false,release=false,negative=false,syn=false;
    std::vector<std::pair<int,int>> triggerEvents;
    while(ControllerInput::Clock::now()<eventDeadline &&
          !(press&&release&&negative&&syn&&triggerEvents.size()==8)){
        input_event events[64];
        const auto count=::read(fd,events,sizeof(events));
        for(ssize_t i=0;i<count/static_cast<ssize_t>(sizeof(input_event));++i){
            const auto& e=events[i];
            if(e.type==EV_KEY && e.code==BTN_SOUTH){press|=e.value==1;release|=e.value==0;}
            if ((e.type==EV_ABS && (e.code==ABS_Z || e.code==ABS_RZ)) ||
                (e.type==EV_KEY && (e.code==BTN_TL2 || e.code==BTN_TR2)))
                triggerEvents.emplace_back(e.code,e.value);
            negative|=e.type==EV_ABS && e.code==ABS_X && e.value==-128;
            syn|=e.type==EV_SYN && e.code==SYN_REPORT;
        }
        if(count<0)std::this_thread::sleep_for(10ms);
    }
    ::close(fd);
    if (triggerEvents!=std::vector<std::pair<int,int>>{{BTN_TL2,1},{BTN_TR2,1},
        {ABS_Z,73},{ABS_RZ,209},{BTN_TL2,0},{BTN_TR2,0},{ABS_Z,0},{ABS_RZ,0}}) return 1;
    if(!(press&&release&&negative&&syn)){std::cerr<<"Missing real evdev transitions\n";return 1;}
    void* sdl=::dlopen("libSDL2-2.0.so.0",RTLD_NOW);
    if(sdl){
        auto init=reinterpret_cast<int(*)(unsigned)>(::dlsym(sdl,"SDL_Init"));
        auto quit=reinterpret_cast<void(*)()>(::dlsym(sdl,"SDL_Quit"));
        auto count=reinterpret_cast<int(*)()>(::dlsym(sdl,"SDL_NumJoysticks"));
        auto nameFor=reinterpret_cast<const char*(*)(int)>(::dlsym(sdl,"SDL_JoystickNameForIndex"));
        auto isController=reinterpret_cast<int(*)(int)>(::dlsym(sdl,"SDL_IsGameController"));
        if(!init||!quit||!count||!nameFor||!isController||init(0x200)<0)return 1;
        auto open=reinterpret_cast<void*(*)(int)>(::dlsym(sdl,"SDL_JoystickOpen"));
        auto close=reinterpret_cast<void(*)(void*)>(::dlsym(sdl,"SDL_JoystickClose"));
        auto update=reinterpret_cast<void(*)()>(::dlsym(sdl,"SDL_JoystickUpdate"));
        auto getAxis=reinterpret_cast<short(*)(void*,int)>(::dlsym(sdl,"SDL_JoystickGetAxis"));
        auto getButton=reinterpret_cast<unsigned char(*)(void*,int)>(::dlsym(sdl,"SDL_JoystickGetButton"));
        if(!open||!close||!update||!getAxis||!getButton)return 1;
        bool found=false;
        for(int i=0;i<count();++i)if(nameFor(i) && std::string(nameFor(i))==name){
            std::cout<<"SDL2 joystick detected; gamecontroller="<<isController(i)<<'\n';
            void* joystick=open(i);
            if(!joystick || !pad.update({0x10,{-128,127,0,0}},error))return 1;
            const auto until=ControllerInput::Clock::now()+2s;
            while(ControllerInput::Clock::now()<until){
                update();
                if(getAxis(joystick,0)<0 && getAxis(joystick,1)>0 && getButton(joystick,0)) {found=true;break;}
                std::this_thread::sleep_for(10ms);
            }
            if(!pad.update({},error))return 1;
            bool released=false;
            const auto releaseUntil=ControllerInput::Clock::now()+2s;
            while(ControllerInput::Clock::now()<releaseUntil){
                update();
                if(getAxis(joystick,0)==0 && !getButton(joystick,0)) {released=true;break;}
                std::this_thread::sleep_for(10ms);
            }
            close(joystick);found=found&&released;
        }
        quit();::dlclose(sdl);
        if(!found){std::cerr<<"evdev works, SDL2 cannot detect device\n";return 1;}
    }else std::cout<<"SDL2 detection unverified: runtime not installed\n";
    if (!testSdl(2, &pad) || !testSdl(3, &pad)) {
        std::cerr << "SDL gamepad mapping or real event check failed\n";
        return 1;
    }
    std::cout<<"PASS kernel evdev create/capabilities/press/release/axes\n";
}
