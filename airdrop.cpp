#define _WIN32_WINNT 0x0601
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2bth.h>
#include <bluetoothapis.h>
#include <shellapi.h>
#include <commdlg.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "User32.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Comdlg32.lib")

namespace fs = std::filesystem;

constexpr UINT WM_TRAYICON          = WM_APP + 1;
constexpr UINT WM_INCOMING_REQUEST  = WM_APP + 2;

constexpr UINT IDM_SEND_LAN         = 1001;
constexpr UINT IDM_SEND_BT          = 1002;
constexpr UINT IDM_OPEN_FOLDER      = 1003;
constexpr UINT IDM_EXIT             = 1004;

constexpr uint16_t DISCOVERY_PORT   = 54545;
constexpr uint16_t LAN_TCP_PORT     = 54546;
constexpr ULONG    BT_RFCOMM_PORT   = 17; // фиксированный канал MVP (0 = авто-выбор с SDP)
constexpr size_t   CHUNK_SIZE       = 256 * 1024; // 256 KB — комфортнее для BT RFCOMM
constexpr char     MAGIC[8]         = {'N', 'F', 'D', 'R', 'O', 'P', '2', '\0'};

struct PeerInfo {
    std::string name;
    std::string ip;
    uint16_t port = LAN_TCP_PORT;
    std::chrono::steady_clock::time_point last_seen;
};

struct IncomingPrompt {
    std::string transport;
    std::string sender;
    std::string filename;
    uint64_t size = 0;
    std::mutex mtx;
    std::condition_variable cv;
    bool ready = false;
    bool accepted = false;
};

struct AppState {
    HWND hwnd = nullptr;
    NOTIFYICONDATAW nid{};
    std::string device_name;
    std::string local_ip;
    fs::path out_dir;

    std::atomic<bool> running{false};
    std::thread t_bcast;
    std::thread t_disc;
    std::thread t_lan_srv;
    std::thread t_bt_srv;

    std::mutex peers_mtx;
    std::map<std::string, PeerInfo> peers;
};

static AppState g_app;

static bool send_all(SOCKET s, const char* buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int chunk = static_cast<int>(std::min<size_t>(len - sent, 1 << 18));
        int n = send(s, buf + sent, chunk, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

static bool recv_all(SOCKET s, char* buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        int chunk = static_cast<int>(std::min<size_t>(len - got, 1 << 18));
        int n = recv(s, buf + got, chunk, 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

static std::wstring to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

static std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

static void show_balloon(const std::wstring& title, const std::wstring& msg) {
    g_app.nid.uFlags |= NIF_INFO;
    wcsncpy_s(g_app.nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(g_app.nid.szInfo, msg.c_str(), _TRUNCATE);
    g_app.nid.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &g_app.nid);
}

static std::string get_local_ip() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return "127.0.0.1";
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    inet_pton(AF_INET, "8.8.8.8", &addr.sin_addr);
    connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    sockaddr_in local{};
    int len = sizeof(local);
    std::string ip = "127.0.0.1";
    if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
        char buf[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) ip = buf;
    }
    closesocket(s);
    return ip;
}

static bool ask_user_accept(const std::string& transport, const std::string& sender,
                            const std::string& filename, uint64_t size) {
    IncomingPrompt prompt{transport, sender, filename, size};
    PostMessageW(g_app.hwnd, WM_INCOMING_REQUEST, 0, reinterpret_cast<LPARAM>(&prompt));

    std::unique_lock<std::mutex> lk(prompt.mtx);
    prompt.cv.wait(lk, [&] { return prompt.ready; });
    return prompt.accepted;
}

static void handle_incoming_stream(SOCKET client, const char* transport_label) {
    char magic[8]{};
    uint32_t meta_len_net = 0;
    if (!recv_all(client, magic, 8) || std::memcmp(magic, MAGIC, 8) != 0 ||
        !recv_all(client, reinterpret_cast<char*>(&meta_len_net), 4)) {
        closesocket(client);
        return;
    }
    uint32_t meta_len = ntohl(meta_len_net);
    if (meta_len == 0 || meta_len > 65536) {
        closesocket(client);
        return;
    }
    std::string meta(meta_len, '\0');
    if (!recv_all(client, meta.data(), meta_len)) {
        closesocket(client);
        return;
    }

    // Простой парсер полей sender|filename|size (разделитель \n для надёжности в MVP)
    std::string sender = "Peer", filename = "received.bin";
    uint64_t filesize = 0;
    {
        std::istringstream iss(meta);
        std::string line;
        while (std::getline(iss, line)) {
            if (line.rfind("sender=", 0) == 0) sender = line.substr(7);
            else if (line.rfind("name=", 0) == 0) filename = fs::path(line.substr(5)).filename().string();
            else if (line.rfind("size=", 0) == 0) filesize = std::strtoull(line.c_str() + 5, nullptr, 10);
        }
    }
    if (filename.empty()) filename = "received.bin";

    if (!ask_user_accept(transport_label, sender, filename, filesize)) {
        send_all(client, "NO\0\0", 4);
        closesocket(client);
        return;
    }
    send_all(client, "OK\0\0", 4);

    fs::path temp_path = g_app.out_dir / (".part_" + filename);
    std::ofstream ofs(temp_path, std::ios::binary | std::ios::trunc);
    std::vector<char> buf(CHUNK_SIZE);
    uint64_t remaining = filesize;

    while (remaining > 0) {
        size_t to_read = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
        if (!recv_all(client, buf.data(), to_read)) {
            ofs.close();
            fs::remove(temp_path);
            show_balloon(L"AirDrop LAN/BT", L"Ошибка передачи: соединение прервано.");
            closesocket(client);
            return;
        }
        ofs.write(buf.data(), static_cast<std::streamsize>(to_read));
        remaining -= to_read;
    }
    ofs.close();

    fs::path target = g_app.out_dir / filename;
    std::error_code ec;
    if (fs::exists(target, ec)) {
        target = g_app.out_dir / (target.stem().string() + "_copy" + target.extension().string());
    }
    fs::rename(temp_path, target, ec);
    show_balloon(L"Файл получен", to_wide(filename + " (" + std::string(transport_label) + ")"));
    closesocket(client);
}

static bool send_stream_to_socket(SOCKET s, const fs::path& file_path) {
    std::error_code ec;
    uint64_t size = fs::file_size(file_path, ec);
    std::string meta = "sender=" + g_app.device_name +
                       "\nname=" + file_path.filename().string() +
                       "\nsize=" + std::to_string(size) + "\n";

    uint32_t meta_len_net = htonl(static_cast<uint32_t>(meta.size()));
    if (!send_all(s, MAGIC, 8) ||
        !send_all(s, reinterpret_cast<const char*>(&meta_len_net), 4) ||
        !send_all(s, meta.data(), meta.size())) {
        return false;
    }

    char resp[4]{};
    if (!recv_all(s, resp, 4) || std::memcmp(resp, "OK\0\0", 4) != 0) {
        MessageBoxW(g_app.hwnd, L"Получатель отклонил передачу.", L"AirDrop", MB_ICONINFORMATION);
        return false;
    }

    std::ifstream ifs(file_path, std::ios::binary);
    std::vector<char> buf(CHUNK_SIZE);
    while (ifs) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        std::streamsize n = ifs.gcount();
        if (n <= 0) break;
        if (!send_all(s, buf.data(), static_cast<size_t>(n))) return false;
    }
    return true;
}

static bool pick_file(HWND owner, fs::path& out_file) {
    wchar_t file_buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"Все файлы (*.*)\0*.*\0";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;
    out_file = fs::path(file_buf);
    return true;
}

static void send_via_lan(HWND owner) {
    fs::path file_path;
    if (!pick_file(owner, file_path)) return;

    std::vector<PeerInfo> snapshot;
    {
        auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(g_app.peers_mtx);
        for (const auto& [_, p] : g_app.peers) {
            if (now - p.last_seen <= std::chrono::seconds(8)) snapshot.push_back(p);
        }
    }
    if (snapshot.empty()) {
        MessageBoxW(owner, L"Пиры в локальной сети не найдены.", L"LAN", MB_ICONWARNING);
        return;
    }

    const PeerInfo& peer = snapshot.front(); // MVP: первый активный пир; дальше — диалог выбора
    std::thread([peer, file_path]() {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(peer.port);
        inet_pton(AF_INET, peer.ip.c_str(), &addr.sin_addr);
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            if (send_stream_to_socket(s, file_path)) {
                show_balloon(L"LAN отправка завершена", to_wide(file_path.filename().string()));
            }
        } else {
            MessageBoxW(g_app.hwnd, L"Не удалось подключиться по LAN.", L"LAN", MB_ICONERROR);
        }
        closesocket(s);
    }).detach();
}

static bool parse_bt_mac(const std::wstring& wmac, BTH_ADDR& out_addr) {
    unsigned int b[6]{};
    if (swscanf_s(wmac.c_str(), L"%02X:%02X:%02X:%02X:%02X:%02X",
                  &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6 &&
        swscanf_s(wmac.c_str(), L"%02X-%02X-%02X-%02X-%02X-%02X",
                  &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    out_addr = 0;
    for (int i = 0; i < 6; ++i) {
        out_addr = (out_addr << 8) | (b[i] & 0xFF);
    }
    return true;
}

static void send_via_bluetooth(HWND owner) {
    fs::path file_path;
    if (!pick_file(owner, file_path)) return;

    // Простой ввод MAC-адреса спаренного ПК (для MVP; в проде — список из BluetoothFindFirstDevice)
    wchar_t mac_buf[64] = L"AA:BB:CC:DD:EE:FF";
    int res = MessageBoxW(owner,
        L"Убедитесь, что оба ПК спарены по Bluetooth и приёмник запущен.\n"
        L"В MVP используется MAC AA:BB:CC:DD:EE:FF — замените его в коде на MAC второго ПК.\nПродолжить отправку?",
        L"Bluetooth RFCOMM", MB_OKCANCEL | MB_ICONQUESTION);
    if (res != IDOK) return;

    BTH_ADDR addr_val = 0;
    if (!parse_bt_mac(mac_buf, addr_val)) return;

    std::thread([addr_val, file_path]() {
        SOCKET s = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
        if (s == INVALID_SOCKET) {
            MessageBoxW(g_app.hwnd, L"Bluetooth RFCOMM сокет недоступен.", L"Bluetooth", MB_ICONERROR);
            return;
        }
        SOCKADDR_BTH sa{};
        sa.addressFamily = AF_BTH;
        sa.btAddr = addr_val;
        sa.port = BT_RFCOMM_PORT;

        if (connect(s, reinterpret_cast<SOCKADDR*>(&sa), sizeof(sa)) == 0) {
            if (send_stream_to_socket(s, file_path)) {
                show_balloon(L"Bluetooth отправка завершена", to_wide(file_path.filename().string()));
            }
        } else {
            MessageBoxW(g_app.hwnd, L"Не удалось подключиться по Bluetooth RFCOMM.", L"Bluetooth", MB_ICONERROR);
        }
        closesocket(s);
    }).detach();
}

static void broadcast_loop() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;
    BOOL bcast = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(DISCOVERY_PORT);
    dst.sin_addr.s_addr = INADDR_BROADCAST;

    std::string payload = g_app.device_name + "|" + g_app.local_ip + "|" + std::to_string(LAN_TCP_PORT);
    while (g_app.running) {
        sendto(s, payload.data(), static_cast<int>(payload.size()), 0,
               reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
        for (int i = 0; i < 20 && g_app.running; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    closesocket(s);
}

static void discovery_loop() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;
    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DISCOVERY_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;
    bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    DWORD timeout_ms = 500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    char buf[1024];
    while (g_app.running) {
        sockaddr_in src{};
        int slen = sizeof(src);
        int n = recvfrom(s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&src), &slen);
        if (n <= 0) continue;
        buf[n] = '\0';
        std::string msg(buf, n);
        auto p1 = msg.find('|'), p2 = msg.find('|', p1 == std::string::npos ? 0 : p1 + 1);
        if (p1 == std::string::npos || p2 == std::string::npos) continue;

        PeerInfo info{msg.substr(0, p1), msg.substr(p1 + 1, p2 - p1 - 1),
                      static_cast<uint16_t>(std::stoi(msg.substr(p2 + 1))),
                      std::chrono::steady_clock::now()};
        if (info.ip == g_app.local_ip && info.port == LAN_TCP_PORT) continue;

        std::lock_guard<std::mutex> lk(g_app.peers_mtx);
        g_app.peers[info.ip + ":" + std::to_string(info.port)] = info;
    }
    closesocket(s);
}

static void lan_server_loop() {
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) return;
    BOOL reuse = TRUE;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(LAN_TCP_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;
    bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    listen(srv, 8);
    u_long nb = 1;
    ioctlsocket(srv, FIONBIO, &nb);

    while (g_app.running) {
        SOCKET c = accept(srv, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        u_long blk = 0;
        ioctlsocket(c, FIONBIO, &blk);
        std::thread([c]() { handle_incoming_stream(c, "LAN"); }).detach();
    }
    closesocket(srv);
}

static void bt_server_loop() {
    SOCKET srv = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
    if (srv == INVALID_SOCKET) return;

    SOCKADDR_BTH sa{};
    sa.addressFamily = AF_BTH;
    sa.btAddr = BTH_ADDR_NULL;
    sa.port = BT_RFCOMM_PORT;

    if (bind(srv, reinterpret_cast<SOCKADDR*>(&sa), sizeof(sa)) != 0 || listen(srv, 4) != 0) {
        closesocket(srv);
        return;
    }

    u_long nb = 1;
    ioctlsocket(srv, FIONBIO, &nb);

    while (g_app.running) {
        SOCKET c = accept(srv, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            continue;
        }
        u_long blk = 0;
        ioctlsocket(c, FIONBIO, &blk);
        std::thread([c]() { handle_incoming_stream(c, "BT"); }).detach();
    }
    closesocket(srv);
}

static void show_tray_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_SEND_LAN, L"Отправить файл по LAN...");
    AppendMenuW(menu, MF_STRING, IDM_SEND_BT,  L"Отправить файл по Bluetooth...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_FOLDER, L"Открыть папку приёма");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Выход");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_TRAYICON:
        if (lParam == WM_RBUTTONUP || lParam == WM_LBUTTONUP) show_tray_menu(hwnd);
        return 0;

    case WM_INCOMING_REQUEST: {
        auto* p = reinterpret_cast<IncomingPrompt*>(lParam);
        std::wstring text = L"Канал: " + to_wide(p->transport) +
                            L"\nОт: " + to_wide(p->sender) +
                            L"\nФайл: " + to_wide(p->filename) +
                            L"\nРазмер: " + std::to_wstring(p->size / 1024) + L" KB\n\nПринять файл?";
        int r = MessageBoxW(hwnd, text.c_str(), L"Входящий файл", MB_YESNO | MB_ICONQUESTION);
        {
            std::lock_guard<std::mutex> lk(p->mtx);
            p->accepted = (r == IDYES);
            p->ready = true;
        }
        p->cv.notify_one();
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_SEND_LAN:
            send_via_lan(hwnd);
            break;
        case IDM_SEND_BT:
            send_via_bluetooth(hwnd);
            break;
        case IDM_OPEN_FOLDER:
            ShellExecuteW(nullptr, L"open", g_app.out_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            break;
        }
        return 0;

    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_app.nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    char host[256]{};
    gethostname(host, sizeof(host));
    g_app.device_name = host;
    g_app.local_ip = get_local_ip();
    const char* prof = std::getenv("USERPROFILE");
    g_app.out_dir = fs::path(prof ? prof : ".") / "Downloads" / "AirDropLAN";
    fs::create_directories(g_app.out_dir);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"AirDropTrayClass";
    RegisterClassExW(&wc);

    g_app.hwnd = CreateWindowExW(0, wc.lpszClassName, L"AirDropTray", 0,
                                 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);

    g_app.nid.cbSize = sizeof(g_app.nid);
    g_app.nid.hWnd = g_app.hwnd;
    g_app.nid.uID = 1;
    g_app.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_app.nid.uCallbackMessage = WM_TRAYICON;
    g_app.nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcsncpy_s(g_app.nid.szTip, L"AirDrop Win32 (LAN + Bluetooth)", _TRUNCATE);
    Shell_NotifyIconW(NIM_ADD, &g_app.nid);

    g_app.running = true;
    g_app.t_bcast   = std::thread(broadcast_loop);
    g_app.t_disc    = std::thread(discovery_loop);
    g_app.t_lan_srv = std::thread(lan_server_loop);
    g_app.t_bt_srv  = std::thread(bt_server_loop);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_app.running = false;
    if (g_app.t_bcast.joinable())   g_app.t_bcast.join();
    if (g_app.t_disc.joinable())    g_app.t_disc.join();
    if (g_app.t_lan_srv.joinable()) g_app.t_lan_srv.join();
    if (g_app.t_bt_srv.joinable())  g_app.t_bt_srv.join();

    WSACleanup();
    return 0;
}
