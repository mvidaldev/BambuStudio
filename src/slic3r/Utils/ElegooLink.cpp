#ifdef _WIN32
#include <boost/asio.hpp>
#include "ElegooLink.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <windows.h>
#include <winhttp.h>

#include "libslic3r/PrintConfig.hpp"
#include "../GUI/I18N.hpp"

namespace Slic3r {
namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;
namespace fs = boost::filesystem;
namespace net = boost::asio;

constexpr unsigned short discovery_port = 3000;
constexpr unsigned short control_port = 3030;
constexpr size_t chunk_size = 1024 * 1024;

// Elegoo Link CC1 LAN protocol, as implemented by Elegoo's public SDK:
// https://github.com/elegooofficial/elegoo-link/tree/main/src/lan/adapters/elegoo_fdm_cc
constexpr int start_print_command = 128;
constexpr int canvas_status_command = 324;

void check_winhttp(bool success, const char *operation, DWORD code)
{
    if (!success)
        throw std::runtime_error(std::string(operation) + " (Windows error " + std::to_string(code) + ")");
}

struct InternetHandle {
    HINTERNET value = nullptr;
    ~InternetHandle() { if (value) WinHttpCloseHandle(value); }
    InternetHandle() = default;
    InternetHandle(const InternetHandle &) = delete;
    InternetHandle &operator=(const InternetHandle &) = delete;
};

std::string request_id()
{
    std::string id = boost::uuids::to_string(boost::uuids::random_generator()());
    id.erase(std::remove(id.begin(), id.end(), '-'), id.end());
    return id;
}

std::string discover(const std::string &host)
{
    using net::ip::udp;
    net::io_context io;
    udp::resolver resolver(io);
    const auto endpoints = resolver.resolve(udp::v4(), host, std::to_string(discovery_port));
    const udp::endpoint destination = endpoints.begin()->endpoint();
    udp::socket socket(io, udp::v4());
    socket.connect(destination);
    socket.send(net::buffer("M99999", 6));
    socket.non_blocking(true);
    std::array<char, 8192> response{};
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    do {
        boost::system::error_code ec;
        const size_t size = socket.receive(net::buffer(response), 0, ec);
        if (!ec) {
            const auto device = json::parse(response.data(), response.data() + size).at("Data");
            std::string model = device.value("MachineName", "");
            if (model != "Centauri Carbon" && model != "Elegoo Centauri Carbon" && model != "ELEGOO Centauri Carbon")
                throw std::runtime_error("This Elegoo Link host supports the original Centauri Carbon.");
            auto board = device.at("MainboardID").get<std::string>();
            if (board.empty())
                throw std::runtime_error("The printer did not report its mainboard ID.");
            return board;
        }
        if (ec != net::error::would_block && ec != net::error::try_again)
            throw boost::system::system_error(ec);
        std::this_thread::sleep_for(25ms);
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("The Centauri Carbon did not answer LAN discovery.");
}

class Connection {
public:
    explicit Connection(const std::string &host) : board(discover(host))
    {
        session.value = WinHttpOpen(L"BambuStudio Elegoo Link", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
        if (!session.value)
            throw std::runtime_error("Could not initialize the Elegoo Link connection.");
        if (!WinHttpSetTimeouts(session.value, 3000, 3000, 3000, 4000))
            throw std::runtime_error("Could not configure Elegoo Link connection timeouts.");
        const auto hostname = wxString::FromUTF8(host).ToStdWstring();
        connection.value = WinHttpConnect(session.value, hostname.c_str(), control_port, 0);
        if (!connection.value)
            throw std::runtime_error("Could not connect to the Centauri Carbon.");
        InternetHandle request;
        request.value = WinHttpOpenRequest(connection.value, L"GET", L"/websocket", nullptr, nullptr, nullptr, 0);
        if (!request.value ||
            !WinHttpSetOption(request.value, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
            !WinHttpSendRequest(request.value, nullptr, 0, nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(request.value, nullptr))
            throw std::runtime_error("Could not open the Elegoo Link WebSocket.");
        websocket.value = WinHttpWebSocketCompleteUpgrade(request.value, 0);
        if (!websocket.value)
            throw std::runtime_error("The printer did not accept the Elegoo Link WebSocket.");
    }

    json request(int command, const json &parameters)
    {
        const auto id = request_id();
        const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::string payload = json{
            {"Id", board}, {"Topic", "sdcp/request/" + board},
            {"Data", {{"Cmd", command}, {"Data", parameters}, {"RequestID", id},
                      {"MainboardID", board}, {"TimeStamp", timestamp}, {"From", 1}}}
        }.dump();
        DWORD error = WinHttpWebSocketSend(websocket.value, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                            payload.data(), static_cast<DWORD>(payload.size()));
        check_winhttp(error == ERROR_SUCCESS, "Elegoo Link send failed", error);

        const auto deadline = std::chrono::steady_clock::now() + 7s;
        std::string message;
        std::array<char, 4096> buffer{};
        while (std::chrono::steady_clock::now() < deadline) {
            DWORD read_size = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE buffer_type;
            error = WinHttpWebSocketReceive(websocket.value, buffer.data(), static_cast<DWORD>(buffer.size()),
                                            &read_size, &buffer_type);
            check_winhttp(error == ERROR_SUCCESS, "Elegoo Link receive failed", error);
            if (buffer_type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
                throw std::runtime_error("The printer closed the Elegoo Link connection.");
            if (buffer_type != WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE &&
                buffer_type != WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
                continue;
            message.append(buffer.data(), read_size);
            if (message.size() > 1024 * 1024)
                throw std::runtime_error("Elegoo Link returned an oversized response.");
            if (buffer_type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
                continue;
            const auto reply = json::parse(message, nullptr, false);
            message.clear();
            if (!reply.is_object() || !reply.contains("Data") || !reply["Data"].is_object())
                continue;
            const auto &reply_data = reply["Data"];
            if (reply_data.value("RequestID", "") != id)
                continue;
            return reply_data.at("Data");
        }
        throw std::runtime_error("The printer did not answer the Elegoo Link request.");
    }

private:
    std::string board;
    InternetHandle session, connection, websocket;
};

std::vector<PrintHostCanvasTray> read_trays(Connection &connection)
{
    const auto result = connection.request(canvas_status_command, json::object());
    if (result.value("Ack", -1) != 0)
        throw std::runtime_error("The printer rejected the CANVAS query.");
    std::vector<PrintHostCanvasTray> trays;
    for (const auto &canvas : result.at("canvas_list")) {
        if (canvas.value("connected", 0) == 0)
            continue;
        for (const auto &tray : canvas.at("tray_list")) {
            const int state = tray.value("status", 0);
            const int index = tray.at("tray_id").get<int>();
            if ((state != 1 && state != 2) || index < 0 || index > 3)
                continue;
            auto material = tray.value("filament_type", "");
            if (material.empty())
                continue;
            trays.push_back({canvas.at("canvas_id").get<int>(), index, std::move(material),
                             tray.value("filament_name", ""), tray.value("filament_color", "")});
        }
    }
    return trays;
}

std::string file_md5(const fs::path &path)
{
    boost::filesystem::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Could not read G-code for upload.");
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!digest || EVP_DigestInit_ex(digest.get(), EVP_md5(), nullptr) != 1)
        throw std::runtime_error("Could not initialize the Elegoo Link checksum.");
    std::array<char, 65536> buffer{};
    while (input.read(buffer.data(), buffer.size()) || input.gcount() > 0) {
        if (EVP_DigestUpdate(digest.get(), buffer.data(), static_cast<size_t>(input.gcount())) != 1)
            throw std::runtime_error("Could not update the Elegoo Link checksum.");
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
    unsigned int size = 0;
    if (!input.eof() || EVP_DigestFinal_ex(digest.get(), bytes.data(), &size) != 1)
        throw std::runtime_error("Could not calculate the Elegoo Link checksum.");
    std::ostringstream result;
    result << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < size; ++i)
        result << std::setw(2) << static_cast<unsigned int>(bytes[i]);
    return result.str();
}

struct UploadChunk {
    fs::path path = fs::temp_directory_path() / fs::unique_path("bambu-elegoo-%%%%-%%%%-%%%%.gcode");
    ~UploadChunk() { boost::system::error_code ec; fs::remove(path, ec); }
};

std::set<int> gcode_tools(const fs::path &path)
{
    boost::filesystem::ifstream input(path);
    if (!input)
        throw std::runtime_error("Could not read G-code tool selections.");
    std::set<int> tools;
    std::string line;
    while (std::getline(input, line)) {
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] != 'T' || start + 1 >= line.size() ||
            line[start + 1] < '0' || line[start + 1] > '9')
            continue;
        tools.insert(std::stoi(line.substr(start + 1)));
    }
    if (!input.eof() || tools.empty())
        throw std::runtime_error("No tool selections were found in the exported Centauri CANVAS G-code.");
    return tools;
}

json checked_mapping(const std::set<int> &tools, const std::vector<PrintHostCanvasMapping> &mappings,
                     const std::vector<PrintHostCanvasTray> &ready_trays)
{
    std::set<int> mapped_tools;
    json result = json::array();
    for (const auto &mapping : mappings) {
        const auto match = std::find(ready_trays.begin(), ready_trays.end(), mapping.tray);
        if (match == ready_trays.end() || !mapped_tools.insert(mapping.tool).second)
            throw std::runtime_error("The CANVAS selection changed. Reopen Send to print and check the spools.");
        result.push_back({{"t", mapping.tool}, {"canvas_id", match->canvas}, {"tray_id", match->tray}});
    }
    if (tools != mapped_tools)
        throw std::runtime_error("The selected CANVAS channels do not cover the tools used by this G-code.");
    return result;
}

std::string normalize_host(std::string host)
{
    if (host.compare(0, 7, "http://") == 0)
        host.erase(0, 7);
    if (!host.empty() && host.back() == '/')
        host.pop_back();
    if (host.size() > 5 && host.compare(host.size() - 5, 5, ":3030") == 0)
        host.resize(host.size() - 5);
    return host;
}

void validate_host(const std::string &host)
{
    if (host.empty() || host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos)
        throw std::runtime_error("Enter the Centauri Carbon LAN hostname or IPv4 address.");
}

} // namespace

ElegooLink::ElegooLink(const DynamicPrintConfig *config)
    : host(normalize_host(config->opt_string("print_host")))
{}

bool ElegooLink::test(wxString &message) const
{
    std::vector<PrintHostCanvasTray> trays;
    return get_canvas_trays(trays, message);
}

wxString ElegooLink::get_test_ok_msg() const { return _L("Connected to the Centauri Carbon through Elegoo Link."); }
wxString ElegooLink::get_test_failed_msg(wxString &message) const { return _L("Elegoo Link connection failed:") + "\n" + message; }

bool ElegooLink::get_canvas_trays(std::vector<PrintHostCanvasTray> &trays, wxString &error) const
{
    try {
        validate_host(host);
        Connection connection(host);
        trays = read_trays(connection);
        return true;
    } catch (const std::exception &e) {
        error = wxString::FromUTF8(e.what());
        return false;
    }
}

bool ElegooLink::upload(PrintHostUpload data, ProgressFn progress, ErrorFn on_error) const
{
    try {
        validate_host(host);
        const std::string filename = data.upload_path.filename().string();
        if (filename.size() < 7 || filename.substr(filename.size() - 6) != ".gcode" ||
            data.upload_path.has_parent_path() || filename.find_first_of("\r\n\"") != std::string::npos)
            throw std::runtime_error("Choose a plain .gcode filename without a directory.");
        const auto total = static_cast<size_t>(fs::file_size(data.source_path));
        if (total == 0)
            throw std::runtime_error("The G-code file is empty.");
        const bool start_print = data.post_action == PrintHostPostUploadAction::StartPrint;
        std::set<int> tools;
        if (start_print) {
            tools = gcode_tools(data.source_path);
            Connection connection(host);
            checked_mapping(tools, data.canvas_map, read_trays(connection));
        }
        const auto checksum = file_md5(data.source_path);
        const auto id = request_id();
        boost::filesystem::ifstream input(data.source_path, std::ios::binary);
        std::vector<char> buffer(chunk_size);
        UploadChunk chunk;
        bool cancelled = false;
        for (size_t offset = 0; offset < total;) {
            const size_t count = (std::min)(chunk_size, total - offset);
            if (!input.read(buffer.data(), count))
                throw std::runtime_error("Could not read G-code upload chunk.");
            {
                boost::filesystem::ofstream output(chunk.path, std::ios::binary);
                output.write(buffer.data(), static_cast<std::streamsize>(count));
                output.close();
                if (!output)
                    throw std::runtime_error("Could not prepare G-code upload chunk.");
            }

            bool accepted = false;
            std::string failure = "The printer did not acknowledge the upload.";
            Http::post("http://" + host + ":3030/uploadFile/upload").timeout_connect(4).timeout_max(45)
                .form_add("Check", "1").form_add("S-File-MD5", checksum)
                .form_add("Offset", std::to_string(offset)).form_add("Uuid", id)
                .form_add("TotalSize", std::to_string(total)).form_add_file("File", chunk.path, filename)
                .on_progress([&](Http::Progress state, bool &cancel) {
                    progress(Http::Progress(0, 0, total, (std::min)(total - 1, offset + (std::min)(state.ulnow, count))), cancel);
                    cancelled = cancel;
                })
                .on_complete([&](std::string body, unsigned) {
                    const auto reply = json::parse(body, nullptr, false);
                    accepted = reply.is_object() && reply.contains("code") && reply["code"] == "000000";
                })
                .on_error([&](std::string body, std::string error, unsigned status) {
                    failure = format_error(body, error, status).ToStdString();
                }).perform_sync();
            if (cancelled)
                return false;
            if (!accepted)
                throw std::runtime_error(failure);
            offset += count;
        }
        if (start_print) {
            progress(Http::Progress(0, 0, total, total - 1), cancelled);
            if (cancelled)
                return false;
            Connection connection(host);
            const auto slot_map = checked_mapping(tools, data.canvas_map, read_trays(connection));
            progress(Http::Progress(0, 0, total, total - 1), cancelled);
            if (cancelled)
                return false;
            const auto result = connection.request(start_print_command,
                {{"Filename", filename}, {"StartLayer", 0}, {"Calibration_switch", 1},
                 {"PrintPlatformType", 0}, {"Tlp_Switch", 0}, {"slot_map", slot_map}, {"path_prefix", "/local"}});
            if (const auto ack = result.value("Ack", -1); ack != 0)
                throw std::runtime_error("The Centauri Carbon rejected print start (ack " + std::to_string(ack) + ").");
        }
        return true;
    } catch (const std::exception &e) {
        on_error(wxString::FromUTF8(e.what()));
        return false;
    }
}

} // namespace Slic3r
#endif
