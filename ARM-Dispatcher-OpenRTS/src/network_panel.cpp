#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "network_panel.hpp"
#include <openrts/net/connection.hpp>
#include <openrts/net/packages.hpp>
#include <openrts/net/play.hpp>
#include <memory>
#include <string>
#include <sstream>
#include <iomanip>

namespace {
constexpr int ID_ADDRESS=101, ID_NICK=102, ID_PASSWORD=103, ID_CONNECT=104, ID_DISCONNECT=105, ID_LOG=106;
constexpr UINT WM_NET_CONNECTED=WM_APP+41;
HWND panel=nullptr, address_edit=nullptr, nick_edit=nullptr, password_edit=nullptr, log_edit=nullptr;
std::shared_ptr<openrts::net::RtsConnection> connection;
struct ConnectResult { std::shared_ptr<openrts::net::RtsConnection> socket; openrts::net::LoginResult login; };

std::wstring read_text(HWND h) {
 int n=GetWindowTextLengthW(h); std::wstring s(static_cast<std::size_t>(n)+1,L'\0');
 GetWindowTextW(h,s.data(),n+1); s.resize(static_cast<std::size_t>(n)); return s;
}
std::u16string as_u16(HWND h) { const auto s=read_text(h); return {s.begin(),s.end()}; }
std::string as_utf8(HWND h) {
 const auto s=read_text(h); if(s.empty()) return {};
 const int n=WideCharToMultiByte(CP_UTF8,0,s.data(),static_cast<int>(s.size()),nullptr,0,nullptr,nullptr);
 std::string out(static_cast<std::size_t>(n),'\0');
 WideCharToMultiByte(CP_UTF8,0,s.data(),static_cast<int>(s.size()),out.data(),n,nullptr,nullptr); return out;
}
void log_line(const std::wstring& s) {
 if(!log_edit) return; const auto line=s+L"\r\n"; const int end=GetWindowTextLengthW(log_edit);
 SendMessageW(log_edit,EM_SETSEL,end,end); SendMessageW(log_edit,EM_REPLACESEL,FALSE,reinterpret_cast<LPARAM>(line.c_str()));
}
void update_buttons() {
 if(!panel) return;
 EnableWindow(GetDlgItem(panel,ID_CONNECT),connection==nullptr);
 EnableWindow(GetDlgItem(panel,ID_DISCONNECT),connection!=nullptr);
}
void connect_server() {
 const auto address=as_utf8(address_edit); const auto nick=as_u16(nick_edit); const auto pass=as_u16(password_edit);
 if(address.empty()||nick.empty()){log_line(L"Вкажіть адресу та ім'я диспетчера.");return;}
 EnableWindow(GetDlgItem(panel,ID_CONNECT),FALSE);
 log_line(L"Підключення TCP і handshake OpenRTS (штатний RtsConnection)...");
 auto candidate=std::make_shared<openrts::net::RtsConnection>();
 auto result=candidate->connect(address,nick,10000,true,pass);
 auto* done=new ConnectResult{candidate,std::move(result)};
 if(!PostMessageW(panel,WM_NET_CONNECTED,0,reinterpret_cast<LPARAM>(done))) delete done;
}
void disconnect_server() {
 if(panel) KillTimer(panel,1);
 if(connection) connection->close();
 connection.reset(); update_buttons(); log_line(L"З'єднання закрито.");
}
void poll_server() {
 if(!connection) return;
 for(const auto& p:connection->receive()) {
  const auto name=openrts::net::package_name(p.id);
  std::wostringstream s;
  s<<L"RX 0x"<<std::uppercase<<std::hex<<std::setw(4)<<std::setfill(L'0')<<p.id<<L"  "
   <<(name.empty()?L"невідомий пакет":std::wstring(name.begin(),name.end()))
   <<L"  ("<<std::dec<<p.body.size()<<L" байт)";
  log_line(s.str());
  using openrts::net::Package;
  if(p.id==openrts::net::id(Package::console_state)) {
   if(const auto state=openrts::net::decode_console_state(p.body)) {
    std::wostringstream summary;
    summary<<L"  ДИСПЕТЧЕРСЬКИЙ СТАН: поїздів "<<state->trains.size()<<L", користувачів "<<state->users.size()
           <<L", сегментів маршрутів "<<state->segments.size()<<L", час "<<std::fixed<<std::setprecision(0)<<state->time<<L" с"
           <<(state->paused?L", пауза":L"")<<(state->admits?L", вхід дозволено":L", вхід заборонено");
    log_line(summary.str());
    for(const auto& t:state->trains) {
     std::wostringstream row;
     row<<L"    Поїзд №"<<t.number<<L" [ID "<<t.id<<L"]  "<<(t.stands?L"стоїть":L"рухається")
        <<L", "<<std::fixed<<std::setprecision(1)<<t.speed*3.6f<<L" км/год, вагонів "<<t.cars
        <<L", стрілок маршруту "<<t.route_junctions<<L", власник "<<t.owner;
     log_line(row.str());
    }
   } else log_line(L"  Помилка декодування console_state (0x45F2).");
  } else if(p.id==openrts::net::id(Package::openrts_console_heads)) {
   if(const auto heads=openrts::net::decode_console_heads(p.body)) {
    log_line(L"  ГОЛОВИ ПОЇЗДІВ: "+std::to_wstring(heads->size()));
    for(const auto& h:*heads) {
     std::wostringstream row; row<<L"    Поїзд "<<h.train<<L": голова "<<static_cast<unsigned>(h.head)
       <<L", напрям "<<static_cast<unsigned>(h.motion)<<(h.head_by_dispatcher?L", задано ДСП":L"");
     log_line(row.str());
    }
   } else log_line(L"  Помилка декодування 0x45E7.");
  } else if(p.id==openrts::net::id(Package::openrts_console_waiting)) {
   if(const auto routes=openrts::net::decode_console_waiting(p.body)) {
    log_line(L"  МАРШРУТИ В ОЧІКУВАННІ: "+std::to_wstring(routes->size()));
    for(const auto& route:*routes) log_line(L"    Поїзд "+std::to_wstring(route.train)+L": "+
      std::wstring(route.why.begin(),route.why.end())+L", очікує "+std::to_wstring(route.waited)+L" с");
   } else log_line(L"  Помилка декодування 0x45E6.");
  } else if(p.id==openrts::net::id(Package::openrts_console_free_routes)) {
   if(const auto routes=openrts::net::decode_console_free_routes(p.body)) {
    log_line(L"  ВІЛЬНІ МАРШРУТИ: "+std::to_wstring(routes->size()));
    for(const auto& route:*routes) log_line(L"    №"+std::to_wstring(route.number)+L" "+
      std::wstring(route.label.begin(),route.label.end())+L", поїзд "+std::to_wstring(route.train));
   } else log_line(L"  Помилка декодування 0x45E1.");
  } else if(p.id==openrts::net::id(Package::openrts_crossings)) {
   if(const auto crossings=openrts::net::decode_crossings(p.body)) {
    log_line(L"  ПЕРЕЇЗДИ OpenRTS: "+std::to_wstring(crossings->size()));
    for(const auto& crossing:*crossings) {
     const wchar_t* state=crossing.state==0?L"відкритий":crossing.state==1?L"попередження / рух":L"закритий";
     std::wostringstream row; row<<L"    UID "<<crossing.uid<<L": "<<state<<L", шлагбаум "
       <<std::fixed<<std::setprecision(0)<<crossing.barrier_position*100.0f<<L"%, до закриття "
       <<crossing.close_remaining<<L" с, прапорці 0x"<<std::hex<<static_cast<unsigned>(crossing.flags);
     log_line(row.str());
    }
   } else log_line(L"  Помилка декодування 0x45DC.");
  }
  if(p.id==openrts::net::id(openrts::net::Package::server_down)) {
   log_line(L"Сервер завершив з'єднання."); KillTimer(panel,1); connection.reset(); update_buttons(); return;
  }
 }
 if(!connection->connected()) { log_line(L"TCP-з'єднання втрачено."); KillTimer(panel,1); connection.reset(); update_buttons(); }
}
LRESULT CALLBACK network_proc(HWND h,UINT m,WPARAM w,LPARAM l) {
 switch(m) {
 case WM_CREATE:
  panel=h;
  CreateWindowW(L"STATIC",L"Адреса сервера:",WS_CHILD|WS_VISIBLE,12,14,110,22,h,nullptr,nullptr,nullptr);
  address_edit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"127.0.0.1:800",WS_CHILD|WS_VISIBLE|WS_TABSTOP|ES_AUTOHSCROLL,125,10,210,26,h,reinterpret_cast<HMENU>(ID_ADDRESS),nullptr,nullptr);
  CreateWindowW(L"STATIC",L"Диспетчер:",WS_CHILD|WS_VISIBLE,350,14,80,22,h,nullptr,nullptr,nullptr);
  nick_edit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"ARM",WS_CHILD|WS_VISIBLE|WS_TABSTOP|ES_AUTOHSCROLL,430,10,110,26,h,reinterpret_cast<HMENU>(ID_NICK),nullptr,nullptr,nullptr);
  CreateWindowW(L"STATIC",L"Пароль:",WS_CHILD|WS_VISIBLE,555,14,60,22,h,nullptr,nullptr,nullptr);
  password_edit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|ES_PASSWORD|ES_AUTOHSCROLL,615,10,150,26,h,reinterpret_cast<HMENU>(ID_PASSWORD),nullptr,nullptr);
  CreateWindowW(L"BUTTON",L"Підключити",WS_CHILD|WS_VISIBLE|WS_TABSTOP,12,46,120,30,h,reinterpret_cast<HMENU>(ID_CONNECT),nullptr,nullptr);
  CreateWindowW(L"BUTTON",L"Відключити",WS_CHILD|WS_VISIBLE|WS_TABSTOP,142,46,120,30,h,reinterpret_cast<HMENU>(ID_DISCONNECT),nullptr,nullptr);
  log_edit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|ES_MULTILINE|ES_AUTOVSCROLL|ES_READONLY|WS_VSCROLL,12,86,750,360,h,reinterpret_cast<HMENU>(ID_LOG),nullptr,nullptr);
  log_line(L"OpenRTS: штатна бібліотека openrts_net, console login 0x4500 / protocol 101.");
  log_line(L"Після входу відображаються фактично отримані пакети сервера.");
  update_buttons(); return 0;
 case WM_COMMAND:
  if(LOWORD(w)==ID_CONNECT){connect_server();return 0;}
  if(LOWORD(w)==ID_DISCONNECT){disconnect_server();return 0;}
  return 0;
 case WM_NET_CONNECTED: {
  std::unique_ptr<ConnectResult> done(reinterpret_cast<ConnectResult*>(l));
  if(!done) return 0;
  if(!done->login.ok()) {
   std::wostringstream s; s<<L"Handshake не пройдено: "<<std::wstring(done->login.error.begin(),done->login.error.end());
   if(done->login.refused) s<<L" (код 0x"<<std::hex<<done->login.refused<<L")";
   log_line(s.str()); update_buttons(); return 0;
  }
  connection=std::move(done->socket);
  const auto& reply=*done->login.reply;
  std::wostringstream s; s<<L"Handshake успішний. Версія: "<<reply.version<<L"; маршрут: "<<std::wstring(reply.route.begin(),reply.route.end());
  log_line(s.str()); log_line(L"Очікування диспетчерських пакетів...");
  update_buttons(); SetTimer(panel,1,200,nullptr); return 0;
 }
 case WM_TIMER: if(w==1){poll_server();return 0;} break;
 case WM_CLOSE: disconnect_server(); DestroyWindow(h); return 0;
 case WM_DESTROY: if(panel==h) panel=nullptr; return 0;
 }
 return DefWindowProcW(h,m,w,l);
}
}
void openNetworkPanel(HWND owner) {
 if(panel&&IsWindow(panel)){ShowWindow(panel,SW_SHOW);SetForegroundWindow(panel);return;}
 static bool registered=false;
 if(!registered){WNDCLASSW c{};c.lpfnWndProc=network_proc;c.hInstance=GetModuleHandleW(nullptr);c.hCursor=LoadCursorW(nullptr,IDC_ARROW);
  c.hbrBackground=reinterpret_cast<HBRUSH>(COLOR_WINDOW+1);c.lpszClassName=L"ArmNetworkPanel";
  if(!RegisterClassW(&c)&&GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)return;registered=true;}
 HWND h=CreateWindowExW(WS_EX_DLGMODALFRAME,L"ArmNetworkPanel",L"ARM Dispatcher — мережа OpenRTS",
  WS_OVERLAPPEDWINDOW,140,120,800,510,owner,nullptr,GetModuleHandleW(nullptr),nullptr);
 if(h) ShowWindow(h,SW_SHOW);
}
