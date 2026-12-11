#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>
#include <map>
#include <utility>
#include <sstream>
#include <cwctype>
#include <winreg.h>
namespace fs=std::filesystem;
static HFONT font; static std::wstring dataDir,routeDir,routeInfo=L"Маршрут не завантажено";
struct Table{std::wstring key,title;std::vector<std::wstring> cols;std::vector<std::vector<std::wstring>> rows;};
static std::vector<Table> tables;
static std::wstring W(const std::string&s){if(s.empty())return{};int n=MultiByteToWideChar(CP_UTF8,0,s.data(),(int)s.size(),0,0);std::wstring r(n,0);MultiByteToWideChar(CP_UTF8,0,s.data(),(int)s.size(),r.data(),n);return r;}
static std::string U(const std::wstring&s){if(s.empty())return{};int n=WideCharToMultiByte(CP_UTF8,0,s.data(),(int)s.size(),0,0,0,0);std::string r(n,0);WideCharToMultiByte(CP_UTF8,0,s.data(),(int)s.size(),r.data(),n,0,0);return r;}
static std::wstring get(HWND h){int n=GetWindowTextLengthW(h);std::wstring s(n+1,0);GetWindowTextW(h,s.data(),n+1);s.resize(n);return s;}
static std::vector<std::wstring> split(const std::wstring&s){std::vector<std::wstring>v;std::wstring a;bool q=false;for(size_t i=0;i<s.size();++i){wchar_t c=s[i];if(c==L'"'){if(q&&i+1<s.size()&&s[i+1]==L'"'){a+=c;++i;}else q=!q;}else if(c==L','&&!q){v.push_back(a);a.clear();}else a+=c;}v.push_back(a);return v;}
static std::wstring quote(const std::wstring&s){std::wstring r=L"\"";for(auto c:s){if(c==L'"')r+=L"\"\"";else r+=c;}return r+L"\"";}
static void save(Table&t){fs::create_directories(dataDir);std::ofstream f(fs::path(dataDir)/(U(t.key)+".csv"),std::ios::binary);for(size_t i=0;i<t.cols.size();++i){if(i)f<<',';f<<U(quote(t.cols[i]));}f<<"\r\n";for(auto&r:t.rows){for(size_t i=0;i<t.cols.size();++i){if(i)f<<',';f<<U(quote(i<r.size()?r[i]:L""));}f<<"\r\n";}}
static void load(Table&t){std::ifstream f(fs::path(dataDir)/(U(t.key)+".csv"),std::ios::binary);std::string line;std::vector<std::wstring> oldCols;bool first=true;while(std::getline(f,line)){if(!line.empty()&&line.back()=='\r')line.pop_back();auto cells=split(W(line));if(first){oldCols=cells;first=false;continue;}std::vector<std::wstring> row(t.cols.size());for(size_t c=0;c<cells.size()&&c<oldCols.size();++c){std::wstring name=oldCols[c];if(t.key==L"timetable"){if(name==L"Прибуття")name=L"План прибуття";if(name==L"Відправлення")name=L"План відправлення";}auto it=std::find(t.cols.begin(),t.cols.end(),name);if(it!=t.cols.end())row[(size_t)(it-t.cols.begin())]=cells[c];}if(!cells.empty())t.rows.push_back(std::move(row));}}
static void init(){tables={
{L"timetable",L"Журнал руху поїздів і локомотивів",{L"№ поїзда",L"Локомотив",L"Станція",L"Колія",L"План прибуття",L"План відправлення",L"Факт прибуття",L"Факт відправлення",L"Примітка"},{}},
{L"du46",L"ДУ-46 — журнал огляду колій, стрілок і пристроїв СЦБ",{L"Дата",L"Час",L"Станція / перегін",L"Колія / стрілка",L"Пристрій СЦБ",L"Виявлена несправність / роботи",L"Початок",L"Закінчення",L"Відповідальний",L"Дозвіл / повідомлення",L"Примітка"},{}},
{L"du58",L"ДУ-58 — журнал диспетчерських розпоряджень",{L"№ розпорядження",L"Дата",L"Час передачі",L"Кому передано",L"Текст розпорядження",L"Час повторення",L"Час виконання",L"Хто прийняв",L"Відмітка про виконання",L"Примітка"},{}},
{L"telegrams",L"Журнал телефонограм",{L"№ телефонограми",L"Дата",L"Час",L"Станція / адресат",L"Передана / прийнята",L"Текст телефонограми",L"Хто передав",L"Хто прийняв",L"Час підтвердження",L"Примітка"},{}},
{L"du61",L"ДУ-61 — попередження",{L"№ поїзда",L"Станція",L"Час",L"Машиніст",L"Текст попередження",L"Підпис",L"Примітка"},{}},
{L"trainsheets",L"Натурні листи",{L"№ поїзда",L"Локомотив",L"Вагони",L"Маса, т",L"Довжина, м",L"Звідки",L"Куди",L"Примітка"},{}},
{L"stations",L"Станції та колії",{L"Станція",L"Код",L"Колія",L"Призначення",L"Примітка"},{}},
{L"events",L"Журнал диспетчера",{L"Час",L"Категорія",L"Подія",L"Поїзд",L"Примітка"},{}}};for(auto&t:tables)load(t);}
static std::vector<int> nodeIds;static std::vector<std::pair<int,int>> nodeEdges;static std::vector<std::wstring> stationNames;static std::vector<std::pair<std::wstring,std::wstring>> routeStationTracks;static HWND graphWindow=nullptr;static HWND routeCombo=nullptr;static std::vector<std::pair<std::wstring,std::wstring>> installedRoutes;
static std::vector<std::string> itemBlocks(const std::string&raw,const std::string&token){
 std::vector<std::string> out;size_t pos=0;
 while((pos=raw.find(token,pos))!=std::string::npos){
  size_t open=raw.find('(',pos+token.size());if(open==std::string::npos)break;
  int depth=0;bool quoted=false;size_t end=open;
  for(;end<raw.size();++end){char c=raw[end];if(c=='"'&&(end==0||raw[end-1]!='\\'))quoted=!quoted;if(quoted)continue;if(c=='(')++depth;else if(c==')'&&--depth==0){out.push_back(raw.substr(open+1,end-open-1));break;}}
  pos=end<raw.size()?end+1:raw.size();
 }
 return out;
}
static std::wstring quotedField(const std::string&block,const char*field){
 std::regex re(std::string(field)+R"rx(\s*\(\s*"([^"]*)")rx",std::regex::icase);std::smatch m;
 return std::regex_search(block,m,re)?W(m[1].str()):L"";
}
static std::string readfile(const fs::path&p){std::ifstream f(p,std::ios::binary);std::string s((std::istreambuf_iterator<char>(f)),{});if(s.size()>1&&(unsigned char)s[0]==0xff&&(unsigned char)s[1]==0xfe){std::wstring w;for(size_t i=2;i+1<s.size();i+=2)w.push_back((wchar_t)((unsigned char)s[i]|((unsigned char)s[i+1]<<8)));return U(w);}if(s.size()>2&&(unsigned char)s[0]==0xef)s.erase(0,3);return s;}
static void loadRoute(const std::wstring&dir){
 routeDir=dir;nodeIds.clear();nodeEdges.clear();stationNames.clear();routeStationTracks.clear();std::error_code ec;
 for(auto&e:fs::recursive_directory_iterator(dir,ec)){
  if(ec)break;if(!e.is_regular_file())continue;auto ext=e.path().extension();
  if(ext==L".tdb"){
   auto raw=readfile(e.path());std::regex startNode(R"(TrackNode\s*\(\s*([0-9]+))",std::regex::icase);
   std::vector<std::pair<size_t,int>>starts;for(std::sregex_iterator i(raw.begin(),raw.end(),startNode),z;i!=z;++i)starts.push_back({(size_t)i->position(),std::stoi((*i)[1])});
   std::regex pin(R"(TrPin\s*\(\s*([0-9]+)\s+([0-9]+)\s*\))",std::regex::icase);
   for(size_t n=0;n<starts.size();++n){size_t from=starts[n].first,to=n+1<starts.size()?starts[n+1].first:raw.size();std::string block=raw.substr(from,to-from);int id=starts[n].second;nodeIds.push_back(id);for(std::sregex_iterator p(block.begin(),block.end(),pin),z;p!=z;++p){int target=std::stoi((*p)[1]);if(target!=id)nodeEdges.push_back({id,target});}}
   // MSTS platform endpoints carry the station name and platform/track name.
   // Read both ends, then deduplicate pairs below.
   for(const auto&block:itemBlocks(raw,"PlatformItem")){
    auto station=quotedField(block,"Station"),platform=quotedField(block,"PlatformName");
    if(!station.empty()&&!platform.empty())routeStationTracks.push_back({station,platform});
    if(!station.empty())stationNames.push_back(station);
   }
  }
  if(ext==L".tit"||ext==L".rdb"||ext==L".trk"){auto raw=readfile(e.path());std::regex re(R"rx(StationName\s*\(\s*"([^"]+)")rx",std::regex::icase);for(std::sregex_iterator i(raw.begin(),raw.end(),re),z;i!=z;++i)stationNames.push_back(W((*i)[1]));}
 }
 std::sort(nodeIds.begin(),nodeIds.end());nodeIds.erase(std::unique(nodeIds.begin(),nodeIds.end()),nodeIds.end());std::sort(nodeEdges.begin(),nodeEdges.end());nodeEdges.erase(std::unique(nodeEdges.begin(),nodeEdges.end()),nodeEdges.end());
 std::sort(stationNames.begin(),stationNames.end());stationNames.erase(std::unique(stationNames.begin(),stationNames.end()),stationNames.end());
 std::sort(routeStationTracks.begin(),routeStationTracks.end());routeStationTracks.erase(std::unique(routeStationTracks.begin(),routeStationTracks.end()),routeStationTracks.end());
 auto st=std::find_if(tables.begin(),tables.end(),[](auto&t){return t.key==L"stations";});
 if(st!=tables.end()){
  st->rows.erase(std::remove_if(st->rows.begin(),st->rows.end(),[](const auto&r){return r.size()>3&&(r[3]==L"Імпортовано з файлів маршруту"||r[3]==L"Імпортовано з TDB (платформа)");}),st->rows.end());
  for(const auto&name:stationNames){bool exists=std::any_of(st->rows.begin(),st->rows.end(),[&](const auto&r){return !r.empty()&&r[0]==name;});if(!exists)st->rows.push_back({name,L"",L"",L"Імпортовано з файлів маршруту",L""});}
  for(const auto&entry:routeStationTracks){bool exists=std::any_of(st->rows.begin(),st->rows.end(),[&](const auto&r){return r.size()>2&&r[0]==entry.first&&r[2]==entry.second;});if(!exists)st->rows.push_back({entry.first,L"",entry.second,L"Імпортовано з TDB (платформа)",L""});}
  save(*st);
 }
 routeInfo=L"Маршрут: "+fs::path(dir).filename().wstring()+L" | вузлів TDB: "+std::to_wstring(nodeIds.size())+L" | з'єднань: "+std::to_wstring(nodeEdges.size())+L" | станцій: "+std::to_wstring(stationNames.size())+L" | платформ/колій: "+std::to_wstring(routeStationTracks.size());
}
struct D{Table*t;HWND list;};
static std::vector<HWND> editControls; static std::vector<std::wstring> editValues; static bool editAccepted=false;
static HWND editStationControl=nullptr,editTrackControl=nullptr;
static void fillTrackCombo(HWND combo,const std::wstring&station){
 if(!combo)return;const auto keep=get(combo);SendMessageW(combo,CB_RESETCONTENT,0,0);
 auto st=std::find_if(tables.begin(),tables.end(),[](const Table&x){return x.key==L"stations";});
 std::vector<std::wstring> tracks;
 if(st!=tables.end()){bool matched=false;for(const auto&sr:st->rows)if(sr.size()>2&&!sr[2].empty()&&!station.empty()&&sr[0]==station){tracks.push_back(sr[2]);matched=true;}if(!matched)for(const auto&sr:st->rows)if(sr.size()>2&&!sr[2].empty())tracks.push_back(sr[2]);}
 std::sort(tracks.begin(),tracks.end());tracks.erase(std::unique(tracks.begin(),tracks.end()),tracks.end());
 for(const auto&track:tracks)SendMessageW(combo,CB_ADDSTRING,0,(LPARAM)track.c_str());SetWindowTextW(combo,keep.c_str());
}
static LRESULT CALLBACK dlgproc(HWND h,UINT m,WPARAM w,LPARAM l){
 if(m==WM_COMMAND&&LOWORD(w)==102&&editStationControl&&editTrackControl&&(HIWORD(w)==CBN_SELCHANGE||HIWORD(w)==CBN_EDITCHANGE)){fillTrackCombo(editTrackControl,get(editStationControl));return 0;}
 if(m==WM_COMMAND&&LOWORD(w)==1){editValues.resize(editControls.size());for(size_t i=0;i<editControls.size();++i)editValues[i]=get(editControls[i]);editAccepted=true;DestroyWindow(h);return 0;}
 if(m==WM_CLOSE){DestroyWindow(h);return 0;}return DefWindowProcW(h,m,w,l);
}
static bool editrow(HWND owner,Table&t,std::vector<std::wstring>&row){
 static bool reg=false;if(!reg){WNDCLASSW c{};c.lpfnWndProc=dlgproc;c.hInstance=GetModuleHandleW(0);c.lpszClassName=L"ArmEdit";c.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);RegisterClassW(&c);reg=true;}
 editControls.clear();editValues.clear();editAccepted=false;editStationControl=nullptr;editTrackControl=nullptr;
 HWND h=CreateWindowExW(WS_EX_DLGMODALFRAME,L"ArmEdit",t.title.c_str(),WS_CAPTION|WS_SYSMENU|WS_POPUP,200,100,620,(int)t.cols.size()*48+90,owner,0,GetModuleHandleW(0),0);std::vector<HWND>ed;
 for(size_t i=0;i<t.cols.size();++i){int y=10+(int)i*44;CreateWindowW(L"STATIC",t.cols[i].c_str(),WS_CHILD|WS_VISIBLE,10,y+4,160,24,h,0,0,0);HWND e=nullptr;
  if(t.key==L"timetable"&&i==2){
   e=CreateWindowExW(WS_EX_CLIENTEDGE,L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|WS_VSCROLL|CBS_DROPDOWN|CBS_AUTOHSCROLL,175,y,410,280,h,(HMENU)102,GetModuleHandleW(0),0);
   SendMessageW(e,CB_SETMINVISIBLE,14,0); // Показувати до 14 рядків; решта доступна прокруткою.
   std::vector<std::wstring>names=stationNames;auto st=std::find_if(tables.begin(),tables.end(),[](const Table&x){return x.key==L"stations";});if(st!=tables.end())for(const auto&sr:st->rows)if(!sr.empty()&&!sr[0].empty())names.push_back(sr[0]);
   std::sort(names.begin(),names.end());names.erase(std::unique(names.begin(),names.end()),names.end());for(const auto&name:names)SendMessageW(e,CB_ADDSTRING,0,(LPARAM)name.c_str());
   SetWindowTextW(e,i<row.size()?row[i].c_str():L"");editStationControl=e;
  }else if(t.key==L"timetable"&&i==3){
   e=CreateWindowExW(WS_EX_CLIENTEDGE,L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|WS_VSCROLL|CBS_DROPDOWN|CBS_AUTOHSCROLL,175,y,410,280,h,(HMENU)103,GetModuleHandleW(0),0);
   SendMessageW(e,CB_SETMINVISIBLE,14,0); // Список колій також прокручується, якщо записів більше.
   editTrackControl=e;fillTrackCombo(e,row.size()>2?row[2]:L"");SetWindowTextW(e,i<row.size()?row[i].c_str():L"");
  }else e=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",i<row.size()?row[i].c_str():L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|ES_AUTOHSCROLL,175,y,410,28,h,(HMENU)(INT_PTR)(100+i),GetModuleHandleW(0),0);
  SendMessageW(e,WM_SETFONT,(WPARAM)font,1);ed.push_back(e);
 }
 editControls=ed;CreateWindowW(L"BUTTON",L"Готово",WS_CHILD|WS_VISIBLE|BS_DEFPUSHBUTTON,405,(int)t.cols.size()*44+18,85,28,h,(HMENU)1,0,0);
 EnableWindow(owner,0);ShowWindow(h,SW_SHOW);MSG msg;while(IsWindow(h)&&GetMessageW(&msg,0,0,0)>0){TranslateMessage(&msg);DispatchMessageW(&msg);}
 EnableWindow(owner,1);SetForegroundWindow(owner);editStationControl=nullptr;editTrackControl=nullptr;if(editAccepted){row=editValues;return true;}return false;
}
static void refresh(D*d){ListView_DeleteAllItems(d->list);for(int r=0;r<(int)d->t->rows.size();++r){LVITEMW it{};it.mask=LVIF_TEXT;it.iItem=r;it.pszText=(wchar_t*)d->t->rows[r][0].c_str();ListView_InsertItem(d->list,&it);for(int c=1;c<(int)d->t->cols.size();++c)ListView_SetItemText(d->list,r,c,(wchar_t*)d->t->rows[r][c].c_str());}}
static LRESULT CALLBACK dataproc(HWND h,UINT m,WPARAM w,LPARAM l){auto*d=(D*)GetWindowLongPtrW(h,GWLP_USERDATA);if(m==WM_CREATE){d=(D*)((CREATESTRUCTW*)l)->lpCreateParams;SetWindowLongPtrW(h,GWLP_USERDATA,(LONG_PTR)d);d->list=CreateWindowExW(WS_EX_CLIENTEDGE,WC_LISTVIEWW,L"",WS_CHILD|WS_VISIBLE|LVS_REPORT|LVS_SHOWSELALWAYS,10,50,900,500,h,(HMENU)10,GetModuleHandleW(0),0);ListView_SetExtendedListViewStyle(d->list,LVS_EX_FULLROWSELECT|LVS_EX_GRIDLINES|LVS_EX_DOUBLEBUFFER);for(int i=0;i<(int)d->t->cols.size();++i){LVCOLUMNW c{};c.mask=LVCF_TEXT|LVCF_WIDTH;c.pszText=(wchar_t*)d->t->cols[i].c_str();c.cx=140;ListView_InsertColumn(d->list,i,&c);}const wchar_t*bs[]={L"Додати",L"Редагувати",L"Видалити",L"Зберегти",L"Імпорт CSV",L"Експорт CSV"};for(int i=0;i<6;++i)CreateWindowW(L"BUTTON",bs[i],WS_CHILD|WS_VISIBLE,10+i*105,10,98,28,h,(HMENU)(INT_PTR)(i+1),0,0);refresh(d);return 0;}if(m==WM_SIZE&&d){MoveWindow(d->list,10,50,LOWORD(l)-20,HIWORD(l)-60,1);return 0;}if(m==WM_COMMAND&&d){int id=LOWORD(w),s=ListView_GetNextItem(d->list,-1,LVNI_SELECTED);if(id==1||id==2){if(id==2&&s<0)return 0;std::vector<std::wstring>r(d->t->cols.size());if(id==2)r=d->t->rows[s];if(editrow(h,*d->t,r)){if(id==1)d->t->rows.push_back(r);else d->t->rows[s]=r;save(*d->t);refresh(d);}return 0;}if(id==3&&s>=0){d->t->rows.erase(d->t->rows.begin()+s);save(*d->t);refresh(d);return 0;}if(id==4){save(*d->t);return 0;}if(id==5||id==6){wchar_t p[MAX_PATH]{};OPENFILENAMEW o{};o.lStructSize=sizeof(o);o.hwndOwner=h;o.lpstrFile=p;o.nMaxFile=MAX_PATH;o.lpstrFilter=L"CSV\0*.csv\0\0";o.Flags=id==5?OFN_FILEMUSTEXIST:OFN_OVERWRITEPROMPT;if((id==5?GetOpenFileNameW(&o):GetSaveFileNameW(&o))){if(id==5){std::ifstream f(p);std::string line;bool first=true;while(std::getline(f,line)){if(first){first=false;continue;}auto r=split(W(line));r.resize(d->t->cols.size());d->t->rows.push_back(r);}refresh(d);save(*d->t);}else{std::ofstream f(p);for(auto&r:d->t->rows){for(size_t i=0;i<r.size();++i){if(i)f<<',';f<<U(quote(r[i]));}f<<"\r\n";}}}return 0;}}if(m==WM_CLOSE){delete d;DestroyWindow(h);return 0;}return DefWindowProcW(h,m,w,l);}
static void openTable(int i,HWND owner){auto*d=new D{&tables[i],0};HWND h=CreateWindowExW(0,L"ArmData",tables[i].title.c_str(),WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN,120,100,1100,650,owner,0,GetModuleHandleW(0),d);ShowWindow(h,SW_SHOW);}
static int timeMinutes(const std::wstring&s){
 if(s.size()<4)return -1;int h=-1,m=-1;
 try{auto p=s.find(L':');if(p==std::wstring::npos)return -1;h=std::stoi(s.substr(0,p));m=std::stoi(s.substr(p+1));}
 catch(...){return -1;}
 return h>=0&&h<=23&&m>=0&&m<=59?h*60+m:-1;
}
static int graphScrollPos=0;
static LRESULT CALLBACK graphproc(HWND h,UINT m,WPARAM w,LPARAM l){
 if(m==WM_VSCROLL||m==WM_MOUSEWHEEL){SCROLLINFO si{};si.cbSize=sizeof(si);si.fMask=SIF_ALL;GetScrollInfo(h,SB_VERT,&si);int pos=si.nPos;
  if(m==WM_MOUSEWHEEL)pos-=((GET_WHEEL_DELTA_WPARAM(w)/WHEEL_DELTA)*3*40);else switch(LOWORD(w)){case SB_LINEUP:pos-=40;break;case SB_LINEDOWN:pos+=40;break;case SB_PAGEUP:pos-=(int)si.nPage;break;case SB_PAGEDOWN:pos+=(int)si.nPage;break;case SB_THUMBTRACK:case SB_THUMBPOSITION:pos=si.nTrackPos;break;case SB_TOP:pos=0;break;case SB_BOTTOM:pos=si.nMax;break;}
  pos=std::clamp(pos,0,(std::max)(0,si.nMax-(int)si.nPage+1));graphScrollPos=pos;si.fMask=SIF_POS;si.nPos=pos;SetScrollInfo(h,SB_VERT,&si,TRUE);InvalidateRect(h,nullptr,TRUE);return 0;}
 if(m==WM_SIZE){InvalidateRect(h,nullptr,TRUE);return 0;}if(m==WM_NCDESTROY){if(graphWindow==h)graphWindow=nullptr;return DefWindowProcW(h,m,w,l);}
 if(m==WM_PAINT){PAINTSTRUCT p;HDC dc=BeginPaint(h,&p);RECT r;GetClientRect(h,&r);FillRect(dc,&r,(HBRUSH)(COLOR_WINDOW+1));const wchar_t*heading=L"ГРАФІК ВИКОНАНОГО РУХУ ПОЇЗДІВ";TextOutW(dc,16,10,heading,(int)wcslen(heading));TextOutW(dc,16,34,routeInfo.c_str(),(int)routeInfo.size());
  auto ttIt=std::find_if(tables.begin(),tables.end(),[](const Table&t){return t.key==L"timetable";});if(ttIt==tables.end()){EndPaint(h,&p);return 0;}auto&tt=*ttIt;
  // Спочатку показуємо всі станції завантаженого маршруту, навіть якщо журнал руху ще порожній.
  // Потім додаємо станції з розкладу, яких немає у файлах маршруту.
  std::vector<std::wstring>stations=stationNames;
  auto addStation=[&](const std::wstring&name){if(!name.empty()&&std::find(stations.begin(),stations.end(),name)==stations.end())stations.push_back(name);};
  if(stations.empty())for(const auto&entry:routeStationTracks)addStation(entry.first);
  auto stationTable=std::find_if(tables.begin(),tables.end(),[](const Table&t){return t.key==L"stations";});
  if(stations.empty()&&stationTable!=tables.end())for(const auto&row:stationTable->rows)if(!row.empty())addStation(row[0]);
  for(const auto&row:tt.rows)if(row.size()>2)addStation(row[2]);
  if(stations.empty()){const wchar_t*msg=L"Станції не знайдені. Перевірте папку маршруту та файли TDB/RDB.";TextOutW(dc,20,90,msg,(int)wcslen(msg));SCROLLINFO si{};si.cbSize=sizeof(si);si.fMask=SIF_RANGE|SIF_PAGE|SIF_POS;si.nMin=0;si.nMax=0;si.nPage=1;si.nPos=0;SetScrollInfo(h,SB_VERT,&si,TRUE);EndPaint(h,&p);return 0;}
  const int left=230,top=118,right=(std::max)(left+160,(int)r.right-35),bottom=(std::max)(top+80,(int)r.bottom-76),width=right-left,visibleHeight=bottom-top,rowHeight=40;
  const int contentHeight=(std::max)(visibleHeight,(int)stations.size()*rowHeight),maxScroll=(std::max)(0,contentHeight-visibleHeight);graphScrollPos=std::clamp(graphScrollPos,0,maxScroll);
  SCROLLINFO si{};si.cbSize=sizeof(si);si.fMask=SIF_RANGE|SIF_PAGE|SIF_POS;si.nMin=0;si.nMax=contentHeight-1;si.nPage=(UINT)visibleHeight;si.nPos=graphScrollPos;SetScrollInfo(h,SB_VERT,&si,TRUE);
  auto xof=[&](int t){return left+(int)((long long)t*width/1440);};auto yof=[&](const std::wstring&name){auto it=std::find(stations.begin(),stations.end(),name);return it==stations.end()?top:top+(int)(it-stations.begin())*rowHeight-graphScrollPos+rowHeight/2;};
  // Не обрізати ліву колонку: назви станцій малюються ліворуч від часової сітки.
  HPEN grid=CreatePen(PS_SOLID,1,RGB(222,226,230));auto old=(HPEN)SelectObject(dc,grid);
  for(int t=0;t<=1440;t+=60){int x=xof(t);MoveToEx(dc,x,top,nullptr);LineTo(dc,x,bottom);if(t%120==0){wchar_t label[16];swprintf_s(label,L"%02d:00",t/60);TextOutW(dc,x-20,top-22,label,(int)wcslen(label));}}
  for(size_t i=0;i<stations.size();++i){int y=top+(int)i*rowHeight-graphScrollPos+rowHeight/2;if(y<top-rowHeight/2||y>bottom+rowHeight/2)continue;MoveToEx(dc,left,y,nullptr);LineTo(dc,right,y);TextOutW(dc,12,y-9,stations[i].c_str(),(int)stations[i].size());}
  SelectObject(dc,old);DeleteObject(grid);std::map<std::wstring,std::vector<const std::vector<std::wstring>*>>trains;for(const auto&row:tt.rows)if(row.size()>=9&&!row[0].empty()&&!row[2].empty())trains[row[0]].push_back(&row);
  auto drawSeries=[&](int arrCol,int depCol,COLORREF color,int style){HPEN pen=CreatePen(style,3,color);auto prev=(HPEN)SelectObject(dc,pen);
   for(auto&train:trains){auto rows=train.second;auto stopTime=[&](const std::vector<std::wstring>*row){int a=timeMinutes((*row)[arrCol]),d=timeMinutes((*row)[depCol]);return a>=0?a:d;};
    std::stable_sort(rows.begin(),rows.end(),[&](auto*a,auto*b){int ta=stopTime(a),tb=stopTime(b);if(ta<0)return false;if(tb<0)return true;return ta<tb;});bool labelled=false;
    for(size_t i=0;i<rows.size();++i){const auto&row=*rows[i];int y=yof(row[2]),a=timeMinutes(row[arrCol]),d=timeMinutes(row[depCol]);
     if(a>=0&&d>=0&&d>=a){MoveToEx(dc,xof(a),y,nullptr);LineTo(dc,xof(d),y);}else if(a>=0){MoveToEx(dc,xof(a),y-5,nullptr);LineTo(dc,xof(a),y+5);}else if(d>=0){MoveToEx(dc,xof(d),y-5,nullptr);LineTo(dc,xof(d),y+5);}
     if(!labelled&&(a>=0||d>=0)){TextOutW(dc,xof(a>=0?a:d)+6,y-17,train.first.c_str(),(int)train.first.size());labelled=true;}
     if(i+1<rows.size()&&d>=0){int na=timeMinutes((*rows[i+1])[arrCol]),ny=yof((*rows[i+1])[2]);if(na>=0){MoveToEx(dc,xof(d),y,nullptr);LineTo(dc,xof(na),ny);}}
    }
   }SelectObject(dc,prev);DeleteObject(pen);};
  drawSeries(4,5,RGB(35,105,175),PS_DASH);drawSeries(6,7,RGB(205,65,55),PS_SOLID);SelectClipRgn(dc,nullptr);
  const wchar_t*plan=L"План — синя пунктирна лінія";const wchar_t*actual=L"Факт — червона суцільна лінія";TextOutW(dc,16,r.bottom-42,plan,(int)wcslen(plan));TextOutW(dc,300,r.bottom-42,actual,(int)wcslen(actual));const wchar_t*axis=L"Час доби 00:00–24:00 →";TextOutW(dc,left,r.bottom-20,axis,(int)wcslen(axis));EndPaint(h,&p);return 0;}
 return DefWindowProcW(h,m,w,l);
}
static std::wstring registryString(HKEY root,const wchar_t* subkey,const wchar_t* value,DWORD view){
 HKEY key=nullptr;std::wstring result;
 if(RegOpenKeyExW(root,subkey,0,KEY_QUERY_VALUE|view,&key)!=ERROR_SUCCESS)return result;
 DWORD type=0,bytes=0;
 if(RegQueryValueExW(key,value,nullptr,&type,nullptr,&bytes)==ERROR_SUCCESS&&(type==REG_SZ||type==REG_EXPAND_SZ)&&bytes>=sizeof(wchar_t)){
  std::vector<wchar_t> buffer(bytes/sizeof(wchar_t)+1,L'\0');
  if(RegQueryValueExW(key,value,nullptr,&type,(LPBYTE)buffer.data(),&bytes)==ERROR_SUCCESS){
   result.assign(buffer.data());
   if(type==REG_EXPAND_SZ){DWORD n=ExpandEnvironmentStringsW(result.c_str(),nullptr,0);if(n){std::vector<wchar_t> expanded(n);ExpandEnvironmentStringsW(result.c_str(),expanded.data(),n);result=expanded.data();}}
  }
 }
 RegCloseKey(key);return result;
}
static fs::path findMstsRoot(){
 const wchar_t* keys[]={L"SOFTWARE\\Microsoft\\Microsoft Games\\Train Simulator\\1.0",L"SOFTWARE\\WOW6432Node\\Microsoft\\Microsoft Games\\Train Simulator\\1.0"};
 const wchar_t* values[]={L"Path",L"InstallPath",L"EXE Path"};
 for(HKEY root:{HKEY_LOCAL_MACHINE,HKEY_CURRENT_USER})for(const auto*key:keys)for(DWORD view:{KEY_WOW64_32KEY,KEY_WOW64_64KEY})for(const auto*value:values){
  auto raw=registryString(root,key,value,view);if(raw.empty())continue;
  fs::path p(raw);std::error_code ec;
  if(fs::is_regular_file(p,ec))p=p.parent_path();
  if(fs::is_directory(p/L"ROUTES",ec))return p;
  if(fs::is_directory(p/L"routes",ec))return p;
 }
 return {};
}
static void discoverInstalledRoutes(){
 installedRoutes.clear();fs::path root=findMstsRoot();if(root.empty())return;
 fs::path routes=root/L"ROUTES";std::error_code ec;
 if(!fs::is_directory(routes,ec))routes=root/L"routes";
 for(fs::directory_iterator it(routes,ec),end;!ec&&it!=end;it.increment(ec)){
  if(!it->is_directory(ec))continue;bool hasTrk=false;
  for(fs::directory_iterator fi(it->path(),ec),fe;!ec&&fi!=fe;fi.increment(ec)){
   if(fi->is_regular_file(ec)){auto ext=fi->path().extension().wstring();std::transform(ext.begin(),ext.end(),ext.begin(),[](wchar_t c){return (wchar_t)towlower(c);});if(ext==L".trk"){hasTrk=true;break;}}
  }
  if(hasTrk)installedRoutes.push_back({it->path().filename().wstring(),it->path().wstring()});
 }
 std::sort(installedRoutes.begin(),installedRoutes.end(),[](const auto&a,const auto&b){return a.first<b.first;});
}
static void selectInstalledRoute(HWND h,int index){
 if(index<0||index>=(int)installedRoutes.size())return;
 loadRoute(installedRoutes[index].second);graphScrollPos=0;
 if(graphWindow&&IsWindow(graphWindow))InvalidateRect(graphWindow,nullptr,TRUE);
 SetWindowTextW(GetDlgItem(h,20),routeInfo.c_str());
}
static void chooseRoute(HWND h){BROWSEINFOW b{};b.hwndOwner=h;b.lpszTitle=L"Оберіть папку маршруту";b.ulFlags=BIF_RETURNONLYFSDIRS|BIF_NEWDIALOGSTYLE;auto pid=SHBrowseForFolderW(&b);if(!pid)return;wchar_t p[MAX_PATH]{};SHGetPathFromIDListW(pid,p);CoTaskMemFree(pid);loadRoute(p);graphScrollPos=0;if(graphWindow&&IsWindow(graphWindow))InvalidateRect(graphWindow,nullptr,TRUE);SetWindowTextW(GetDlgItem(h,20),routeInfo.c_str());}
static LRESULT CALLBACK mainproc(HWND h,UINT m,WPARAM w,LPARAM l){if(m==WM_CREATE){font=(HFONT)GetStockObject(DEFAULT_GUI_FONT);const wchar_t*bs[]={L"Відкрити маршрут",L"Графік виконання",L"Журнал руху поїздів і локомотивів",L"ДУ-61",L"ДУ-46 СЦБ",L"ДУ-58",L"Журнал телефонограм",L"Натурні листи",L"Станції / колії",L"Журнал диспетчера"};for(int i=0;i<10;++i){int x=10+(i%5)*238,y=10+(i/5)*42;HWND c=CreateWindowW(L"BUTTON",bs[i],WS_CHILD|WS_VISIBLE, x,y,228,32,h,(HMENU)(INT_PTR)(i+1),GetModuleHandleW(0),0);SendMessageW(c,WM_SETFONT,(WPARAM)font,1);}CreateWindowW(L"STATIC",L"Маршрут MSTS:",WS_CHILD|WS_VISIBLE,10,102,105,25,h,0,0,0);CreateWindowW(L"STATIC",routeInfo.c_str(),WS_CHILD|WS_VISIBLE,10,135,1150,45,h,(HMENU)20,0,0);routeCombo=CreateWindowExW(WS_EX_CLIENTEDGE,L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|WS_VSCROLL|CBS_DROPDOWNLIST,120,98,430,260,h,(HMENU)21,GetModuleHandleW(0),0);SendMessageW(routeCombo,WM_SETFONT,(WPARAM)font,1);discoverInstalledRoutes();for(const auto&rt:installedRoutes)SendMessageW(routeCombo,CB_ADDSTRING,0,(LPARAM)rt.first.c_str());if(!installedRoutes.empty()){SendMessageW(routeCombo,CB_SETCURSEL,0,0);selectInstalledRoute(h,0);}else SetWindowTextW(GetDlgItem(h,20),L"MSTS у реєстрі не знайдено або папка ROUTES порожня. Можна відкрити маршрут вручну.");return 0;}if(m==WM_COMMAND){int i=LOWORD(w);if(i==21&&HIWORD(w)==CBN_SELCHANGE){selectInstalledRoute(h,(int)SendMessageW(routeCombo,CB_GETCURSEL,0,0));return 0;}if(i==1)chooseRoute(h);if(i==2){graphScrollPos=0;HWND g=CreateWindowW(L"ArmGraph",L"Графік виконаного руху поїздів і локомотивів — 00:00–24:00",WS_OVERLAPPEDWINDOW|WS_VSCROLL,100,100,1200,800,h,0,GetModuleHandleW(0),0);graphWindow=g;ShowWindow(g,SW_SHOW);}if(i>=3&&i<=10){const int tableIndex[]={0,4,1,2,3,5,6,7};openTable(tableIndex[i-3],h);}return 0;}if(m==WM_CLOSE){for(auto&t:tables)save(t);DestroyWindow(h);return 0;}if(m==WM_DESTROY){PostQuitMessage(0);return 0;}return DefWindowProcW(h,m,w,l);}
int WINAPI wWinMain(HINSTANCE in,HINSTANCE,PWSTR,int show){INITCOMMONCONTROLSEX ic{sizeof(ic),ICC_LISTVIEW_CLASSES};InitCommonControlsEx(&ic);wchar_t p[MAX_PATH]{};GetEnvironmentVariableW(L"LOCALAPPDATA",p,MAX_PATH);dataDir=std::wstring(p)+L"\\ARM-Dispatcher-Offline";init();WNDCLASSW c{};c.hInstance=in;c.hCursor=LoadCursor(0,IDC_ARROW);c.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);c.lpfnWndProc=mainproc;c.lpszClassName=L"ArmMain";RegisterClassW(&c);c.lpfnWndProc=dataproc;c.lpszClassName=L"ArmData";RegisterClassW(&c);c.lpfnWndProc=graphproc;c.lpszClassName=L"ArmGraph";RegisterClassW(&c);HWND h=CreateWindowW(L"ArmMain",L"АРМ диспетчера — автономний режим (без OpenRTS)",WS_OVERLAPPEDWINDOW,100,100,1240,210,0,0,in,0);if(!h)return 1;ShowWindow(h,show);MSG m;while(GetMessageW(&m,0,0,0)>0){TranslateMessage(&m);DispatchMessageW(&m);}return (int)m.wParam;}
