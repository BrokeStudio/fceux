#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include "rainbow_esp.h"
#include "rainbow_fs.h"
#include "RNBW/pping.h"

#include "../fceu.h"
#include "../utils/crc32.h"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <curl/curl.h>
#include <cstring>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <utility>

#ifdef _WIN32

#define ERR_MSG_SIZE 513

// UDP networking
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <iphlpapi.h>
#include <ws2tcpip.h>
#pragma comment(lib,"ws2_32.lib")
#pragma comment(lib, "IPHLPAPI.lib")

// Compatibility hacks
typedef SSIZE_T ssize_t;
#define bzero(b,len) (memset((b), '\0', (len)), (void) 0)
#define cast_network_payload(x) reinterpret_cast<char*>(x)
#define close_sock(x) closesocket(x)

#else

// UDP networking
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <netdb.h>
#include <unistd.h>

// Compatibility hacks
#define cast_network_payload(x) reinterpret_cast<void*>(x)
#define close_sock(x) ::close(x)

#endif

#ifndef RAINBOW_DEBUG_ESP
#define RAINBOW_DEBUG_ESP 0
#endif

#if RAINBOW_DEBUG_ESP >= 1
#define UDBG(...) rainbowLog(__VA_ARGS__)
#else
#define UDBG(...)
#endif

#if RAINBOW_DEBUG_ESP >= 2
#define UDBG_FLOOD(...) rainbowLog(__VA_ARGS__)
#else
#define UDBG_FLOOD(...)
#endif

namespace
{
	template<typename T>
	std::string toHex(T value)
	{
		std::ostringstream stream;

		stream << std::uppercase
						<< std::hex
						<< std::setfill('0')
						<< std::setw(sizeof(T) * 2)
						<< static_cast<uint64_t>(value);

		return stream.str();
	}

	void rainbowLog(const std::string& message)
	{
			FCEU_printf("%s\n", message.c_str());
	}

#if RAINBOW_DEBUG_ESP >= 1
	uint64_t wall_clock_milli()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	}
#endif
}

namespace
{
	std::array<string, NUM_FILE_PATHS> dir_names = { "save", "roms", "user" };

	int GetLastSocketError()
	{
#ifdef _WIN32
		return WSAGetLastError();
#else
		return errno;
#endif
	}

	bool IsTemporarySocketError(int error)
	{
#ifdef _WIN32
		return error == WSAEWOULDBLOCK || error == WSAEINTR || error == WSAEINPROGRESS;
#else
		return error == EAGAIN || error == EWOULDBLOCK || error == EINTR || error == EINPROGRESS;
#endif
	}

	void CloseSocket(int& socket)
	{
		if(socket != -1) {
			close_sock(socket);
			socket = -1;
		}
	}

	bool InitializeCurl()
	{
		struct CurlLibrary
		{
			CURLcode status = curl_global_init(CURL_GLOBAL_DEFAULT);
			~CurlLibrary() { if(status == CURLE_OK) curl_global_cleanup(); }
		};
		static const CurlLibrary library;
		return library.status == CURLE_OK;
	}

	struct DirectoryItem
	{
		string name;
		bool folder;
	};

	string NormalizeNameForComparison(string name, RainbowFsTarget target)
	{
		if(target == RainbowFsTarget::SdCard) {
			for(char& character : name) {
				if(character >= 'a' && character <= 'z') character = static_cast<char>(character - 'a' + 'A');
			}
		}
		return name;
	}

	vector<DirectoryItem> GetDirectoryItems(const RainbowFsImage& image, string directory, uint8_t fileTypes)
	{
		if(directory.size() > 1 && directory.back() == '/') directory.pop_back();
		string prefix = directory == "/" ? "/" : directory + "/";
		vector<DirectoryItem> result;
		std::set<string> seen;
		auto addPath = [&](const string& path, bool isFile) {
			if(NormalizeNameForComparison(path, image.target).compare(0, prefix.size(), NormalizeNameForComparison(prefix, image.target)) != 0) return;
			string remainder = path.substr(prefix.size());
			if(remainder.empty()) return;
			size_t slash = remainder.find('/');
			bool folder = slash != string::npos || !isFile;
			string name = slash == string::npos ? remainder : remainder.substr(0, slash);
			if((folder && fileTypes == 0) || (!folder && fileTypes == 1)) return;
			string key = NormalizeNameForComparison(name, image.target);
			if(seen.insert(key).second) result.push_back({ std::move(name), folder });
		};
		for(const string& folder : image.folders) addPath(folder, false);
		for(const RainbowFsFile& file : image.files) addPath(file.path, true);
		std::sort(result.begin(), result.end(), [&](const DirectoryItem& left, const DirectoryItem& right) {
			return NormalizeNameForComparison(left.name, image.target) < NormalizeNameForComparison(right.name, image.target);
		});
		return result;
	}
}

RainbowFsFile* RainbowEsp::GetWorkingFile()
{
	return working_file.active ? getFileSystem(working_file.drive).FindFile(working_file.path) : nullptr;
}

const RainbowFsFile* RainbowEsp::GetWorkingFile() const
{
	return working_file.active ? getFileSystem(working_file.drive).FindFile(working_file.path) : nullptr;
}

struct RainbowEsp::SecureConnection
{
	CURL* client = curl_easy_init();
	CURLM* multi = curl_multi_init();
	bool connected = false;
	deque<vector<uint8_t>> pending;
	size_t offset = 0;

	~SecureConnection()
	{
		if(multi && client) curl_multi_remove_handle(multi, client);
		if(client) curl_easy_cleanup(client);
		if(multi) curl_multi_cleanup(multi);
	}

	bool start(const string& host, uint16_t port)
	{
		// SERVER_SET_SETTINGS supplies a hostname, never a URL or credentials.
		if(!client || !multi || !port || host.empty() ||
			host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") != string::npos) {
			return false;
		}

		// Use HTTPS only for TLS setup. The game owns the byte stream after the handshake.
		string url = "https://" + host + ":" + std::to_string(port);
		return curl_easy_setopt(client, CURLOPT_URL, url.c_str()) == CURLE_OK &&
			curl_easy_setopt(client, CURLOPT_PROXY, "") == CURLE_OK &&
			curl_easy_setopt(client, CURLOPT_CONNECT_ONLY, 1L) == CURLE_OK &&
			curl_easy_setopt(client, CURLOPT_SSL_ENABLE_ALPN, 0L) == CURLE_OK &&
			curl_easy_setopt(client, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
			curl_easy_setopt(client, CURLOPT_CONNECTTIMEOUT, 15L) == CURLE_OK &&
			curl_multi_add_handle(multi, client) == CURLM_OK;
	}

	bool poll(deque<deque<uint8_t>>& messages)
	{
		if(!connected) {
			int running = 0;
			if(curl_multi_perform(multi, &running) != CURLM_OK) return false;
			if(running) return true;

			int remaining = 0;
			CURLMsg* result = curl_multi_info_read(multi, &remaining);
			if(!result || result->msg != CURLMSG_DONE || result->data.result != CURLE_OK) {
				UDBG("[Rainbow] TLS connection failed");
				return false;
			}
			// CONNECT_ONLY requires the easy handle to stay attached until disconnect.
			connected = true;
		}

		if(!pending.empty()) {
			const auto& data = pending.front();
			size_t sent = 0;
			CURLcode result = curl_easy_send(client, data.data() + offset, data.size() - offset, &sent);
			if(result == CURLE_OK) {
				offset += sent;
				if(offset == data.size()) {
					pending.pop_front();
					offset = 0;
				}
			} else if(result != CURLE_AGAIN) {
				return false;
			}
		}

		// Let TCP apply backpressure while the game drains queued messages.
		if(messages.size() >= 256) return true;
		uint8_t data[254];
		size_t received = 0;
		CURLcode result = curl_easy_recv(client, data, sizeof(data), &received);
		if(result == CURLE_AGAIN) return true;
		if(result != CURLE_OK || !received) return false;

		deque<uint8_t> message { static_cast<uint8_t>(received + 1), static_cast<uint8_t>(fromesp_cmds_t::MESSAGE_FROM_SERVER) };
		message.insert(message.end(), data, data + received);
		messages.push_back(std::move(message));
		return true;
	}
};

struct RainbowEsp::Download
{
	RainbowFsTarget drive;
	string filename;
	std::thread worker;
	std::atomic<bool> cancel { false };
	std::atomic<bool> ready { false };
	std::mutex mutex;
	std::condition_variable processed;

	CURL* curl = nullptr;
	long status = 0;
	CURLcode error = CURLE_OK;
	file_download_results_t result = file_download_results_t::SUCCESS;
	bool opened = false;
	bool memoryError = false;
	bool done = false;
	const char* data = nullptr;
	size_t length = 0;

	bool accepted() const
	{
		return status == 200 || status == 203 || status == 204;
	}

	// Only the emulation thread touches the filesystem. Keep libcurl's buffer
	// alive until it has consumed this chunk, without buffering a second file.
	bool deliver(const char* buffer, size_t count)
	{
		std::unique_lock<std::mutex> lock(mutex);
		data = buffer;
		length = count;
		ready = true;
		processed.wait(lock, [this]() { return !ready || cancel; });
		return !cancel && result == file_download_results_t::SUCCESS;
	}

	static size_t header(char* ptr, size_t size, size_t count, void* context)
	{
		Download& request = *static_cast<Download*>(context);
		size_t bytes = size * count;
		if(!request.opened && ((bytes == 2 && ptr[0] == '\r' && ptr[1] == '\n') || (bytes == 1 && ptr[0] == '\n'))) {
			curl_easy_getinfo(request.curl, CURLINFO_RESPONSE_CODE, &request.status);
			if(request.status < 200) return bytes;
			// Stop before reading an error page. A 204 still opens an empty file.
			if(!request.accepted() || !request.deliver(nullptr, 0)) return 0;
		}
		return bytes;
	}

	static size_t write(char* ptr, size_t size, size_t count, void* context)
	{
		Download& request = *static_cast<Download*>(context);
		size_t bytes = size * count;
		return request.opened && request.deliver(ptr, bytes) ? bytes : 0;
	}

	static int progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
	{
		return static_cast<Download*>(context)->cancel ? 1 : 0;
	}

	void run(const string& url)
	{
		curl = curl_easy_init();
		if(curl) {
			curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
			curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
			curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
			curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 15L);
			curl_easy_setopt(curl, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
			curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header);
			curl_easy_setopt(curl, CURLOPT_HEADERDATA, this);
			curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write);
			curl_easy_setopt(curl, CURLOPT_WRITEDATA, this);
			curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
			curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
			curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
			error = curl_easy_perform(curl);
			curl_easy_cleanup(curl);
		} else {
			error = CURLE_FAILED_INIT;
		}
		done = true;
		ready = true;
	}
};

RainbowEsp::RainbowEsp(const string& fsPath)
{
	UDBG("[Rainbow] RainbowEsp constructor");

	this->fsPath = fsPath;
	this->fileSystems[0].target = RainbowFsTarget::EspFlash;
	this->fileSystems[1].target = RainbowFsTarget::SdCard;

#ifdef _WIN32
	// Initialize winsock
	WSAData d;
	int wsa_result = WSAStartup(MAKEWORD(2, 2), &d);
	if(wsa_result != 0) {
		string wsa_err = string("error code ") + std::to_string(wsa_result);
		LPWSTR wsa_msg = NULL;
		if(FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM, NULL, wsa_result, 0, (LPWSTR)&wsa_msg, 0, NULL) > 0) {
			std::wstring wmsg(wsa_msg);
			wsa_err = string(wmsg.begin(), wmsg.end());
			if(!wsa_err.empty() && wsa_err.back() == '\n') wsa_err.pop_back();
		}
		LocalFree(wsa_msg);
		UDBG("[Rainbow] Windows Sockets failure: " + wsa_err);
	}
#endif

	// Get default host/port
#ifdef _WIN32
	char* value = nullptr;
	size_t len;

	if(_dupenv_s(&value, &len, "RAINBOW_SERVER_ADDR") == 0 && value != nullptr) {
		this->server_settings_address = string(value);
		this->default_server_settings_address = string(value);
	}

	free(value);

	if(_dupenv_s(&value, &len, "RAINBOW_SERVER_PORT") == 0 && value != nullptr) {
		std::istringstream port_iss(value);
		port_iss >> this->server_settings_port;
		this->default_server_settings_port = this->server_settings_port;
	}

	free(value);
#else
	char const* hostname = ::getenv("RAINBOW_SERVER_ADDR");
	if(hostname == nullptr) hostname = "";
	this->server_settings_address = hostname;
	this->default_server_settings_address = hostname;

	char const* port_cstr = ::getenv("RAINBOW_SERVER_PORT");
	if(port_cstr == nullptr) port_cstr = "0";
	std::istringstream port_iss(port_cstr);
	port_iss >> this->server_settings_port;
	this->default_server_settings_port = this->server_settings_port;
#endif

	// Clear UDP address pool
	for(size_t i = 0; i < 16; i++) {
		this->ipAddressPool[i].ipAddress = "";
		this->ipAddressPool[i].port = 0;
	}

	// Init fake registered networks
	this->networks[0].ssid = "EMULATOR_SSID";
	this->networks[0].pass = "EMULATOR_PASS";
	this->networks[0].active = true;
	this->networks[1].ssid = "";
	this->networks[1].pass = "";
	this->networks[1].active = false;
	this->networks[2].ssid = "";
	this->networks[2].pass = "";
	this->networks[2].active = false;

	// load file sytems
	this->loadFileSystems();
}

RainbowEsp::~RainbowEsp()
{
	UDBG("[Rainbow] RainbowEsp destructor");
	cancelDownload();
	cancelPing();
	this->saveFileSystems();
	this->closeConnection();
}

void RainbowEsp::rx(uint8_t v)
{
	UDBG_FLOOD("[Rainbow] ESP rx " + toHex(v));
	if(this->msg_first_byte) {
		this->msg_first_byte = false;
		this->msg_length = v + 1;
	}
	this->rx_buffer.push_back(v);

	if(this->rx_buffer.size() == this->msg_length) {
		this->processBufferedMessage();
		this->msg_first_byte = true;
	}
}

uint8_t RainbowEsp::tx()
{
	// Refresh buffer from network
	this->receiveDataFromServer();
	receivePingResult();
	receiveDownloadResult();

	// Fill buffer with the next message (if needed)
	if(this->tx_buffer.empty() && !this->tx_messages.empty()) {
		deque<uint8_t> message = this->tx_messages.front();
		this->tx_buffer.insert(this->tx_buffer.end(), message.begin(), message.end());
		this->tx_messages.pop_front();
	}

	// Get byte from buffer
	if(!this->tx_buffer.empty()) {
		last_byte_read = this->tx_buffer.front();
		this->tx_buffer.pop_front();
	}

	UDBG_FLOOD("[Rainbow] ESP tx " + toHex(last_byte_read));
	return last_byte_read;
}

bool RainbowEsp::getDataReadyIO()
{
	this->receiveDataFromServer();
	receivePingResult();
	receiveDownloadResult();
	return !(this->tx_buffer.empty() && this->tx_messages.empty());
}

void RainbowEsp::processBufferedMessage()
{
	assert(this->rx_buffer.size() >= 2); // Buffer must contain exactly one message, minimal message is two bytes (length + type)
	uint8_t const message_size = this->rx_buffer.front();
	assert(message_size >= 1); // minimal payload is one byte (type)
	assert(this->rx_buffer.size() == static_cast<deque<uint8_t>::size_type>(message_size) + 1); // Buffer size must match declared payload size

	receivePingResult();
	receiveDownloadResult();

	// Process the message in RX buffer
	switch(static_cast<toesp_cmds_t>(this->rx_buffer.at(1))) {

		// ESP CMDS

		case toesp_cmds_t::ESP_GET_STATUS:
			UDBG("[Rainbow] ESP received command ESP_GET_STATUS");
			this->tx_messages.push_back({
				2,
				static_cast<uint8_t>(fromesp_cmds_t::READY),
				static_cast<uint8_t>(isSdCardFilePresent ? 1 : 0)
			});
			break;
		case toesp_cmds_t::DEBUG_GET_LEVEL:
			UDBG("[Rainbow] ESP received command DEBUG_GET_LEVEL");
			this->tx_messages.push_back({
				2,
				static_cast<uint8_t>(fromesp_cmds_t::DEBUG_LEVEL),
				static_cast<uint8_t>(this->debug_config)
			});
			break;
		case toesp_cmds_t::DEBUG_SET_LEVEL:
			UDBG("[Rainbow] ESP received command DEBUG_SET_LEVEL");
			if(message_size != 2) {
				break;
			}
			this->debug_config = this->rx_buffer.at(2) & (DBG_CFG_DEV_LOG | DBG_CFG_SERIAL | DBG_CFG_NETWORK);
			UDBG("[Rainbow] Debug level set to: " + std::to_string(this->debug_config));
			break;
		case toesp_cmds_t::DEBUG_LOG:
		{
			UDBG("[Rainbow] ESP received command DEBUG_LOG");
			string dbgMessage = "[Rainbow] Data: ";
			static bool isRainbowDebugEnabled = RAINBOW_DEBUG_ESP > 0;
			if(isRainbowDebugEnabled || (this->debug_config & 1)) {
				for(deque<uint8_t>::const_iterator cur = this->rx_buffer.begin() + 2; cur < this->rx_buffer.end(); ++cur) {
					dbgMessage += toHex(*cur) + " ";
				}
				UDBG(dbgMessage);
			}
			break;
		}
		case toesp_cmds_t::BUFFER_CLEAR_RX_TX:
			UDBG("[Rainbow] ESP received command BUFFER_CLEAR_RX_TX");
			this->receiveDataFromServer();
			this->tx_buffer.clear();
			this->tx_messages.clear();
			this->rx_buffer.clear();
			break;
		case toesp_cmds_t::BUFFER_DROP_FROM_ESP:
			UDBG("[Rainbow] ESP received command BUFFER_DROP_FROM_ESP");
			if(message_size == 3) {
				uint8_t const message_type = this->rx_buffer.at(2);
				uint8_t const n_keep = this->rx_buffer.at(3);

				size_t i = 0;
				for(
					deque<deque<uint8_t>>::iterator message = this->tx_messages.end();
					message != this->tx_messages.begin();
				) {
					--message;
					if(message->at(1) == message_type) {
						++i;
						if(i > n_keep) {
							UDBG("[Rainbow] ESP erase message: index=" + std::to_string(message - this->tx_messages.begin()));
							message = this->tx_messages.erase(message);
						} else {
							UDBG("[Rainbow] ESP keep message: index=" + std::to_string(message - this->tx_messages.begin()) + " - too recent");
						}
					} else {
						UDBG("[Rainbow] ESP keep message: index=" + std::to_string(message - this->tx_messages.begin()) + " - bad type");
					}
				}
			}
			break;
		case toesp_cmds_t::ESP_GET_FIRMWARE_VERSION:
			UDBG("[Rainbow] ESP received command ESP_GET_FIRMWARE_VERSION");
			this->tx_messages.push_back({ 19, static_cast<uint8_t>(fromesp_cmds_t::ESP_FIRMWARE_VERSION), 17, 'E', 'M', 'U', 'L', 'A', 'T', 'O', 'R', '_', 'F', 'I', 'R', 'M', 'W', 'A', 'R', 'E' });
			break;

		case toesp_cmds_t::ESP_FACTORY_RESET:
			UDBG("[Rainbow] ESP received command ESP_FACTORY_SETTINGS");
			UDBG("[Rainbow] ESP_FACTORY_SETTINGS has no use here");
			this->tx_messages.push_back({ 2,static_cast<uint8_t>(fromesp_cmds_t::ESP_FACTORY_RESET),static_cast<uint8_t>(esp_factory_reset_t::ERROR_WHILE_SAVING_CONFIG) });
			break;

		case toesp_cmds_t::ESP_RESTART:
			UDBG("[Rainbow] ESP received command ESP_RESTART");
			UDBG("[Rainbow] ESP_RESTART has no use here");
			break;

			// WIFI CMDS

		case toesp_cmds_t::WIFI_GET_STATUS:
			UDBG("[Rainbow] ESP received command WIFI_GET_STATUS");
			this->tx_messages.push_back({ 4, static_cast<uint8_t>(fromesp_cmds_t::WIFI_STATUS), 2, 0, 3 }); // Simple answer, wifi is ok
			break;

		case toesp_cmds_t::WIFI_GET_SSID:
		{
			UDBG("[Rainbow] ESP received command WIFI_GET_SSID");
			bool networkConnected = false;
			if(message_size == 1 &&
				(this->wifi_config & static_cast<uint8_t>(wifi_config_flags_t::WIFI_STATION_ENABLE)) == static_cast<uint8_t>(wifi_config_flags_t::WIFI_STATION_ENABLE)) {
				char ipAddr[sizeof(sockaddr::sa_data)];
				networkConnected = this->getIpMacAddresses(NULL, ipAddr);
			}

			if(networkConnected) {
				this->tx_messages.push_back({ 15, static_cast<uint8_t>(fromesp_cmds_t::SSID), 13, 'E', 'M', 'U', 'L', 'A', 'T', 'O', 'R', '_', 'S', 'S', 'I', 'D' });
			} else {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::SSID) });
			}
			break;
		}

		// WIFI_GET_IP_ADDRESS command will just return machine IP address
		case toesp_cmds_t::WIFI_GET_IP_ADDRESS:
		{
			UDBG("[Rainbow] ESP received command WIFI_GET_IP_ADDRESS");

			if(message_size > 2) {
				this->tx_messages.push_back({
					1,
					static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS)
				});
				break;
			}

			if((this->wifi_config & static_cast<uint8_t>(wifi_config_flags_t::WIFI_STATION_ENABLE)) != static_cast<uint8_t>(wifi_config_flags_t::WIFI_STATION_ENABLE)) {
				this->tx_messages.push_back({
					1,
					static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS)
				});
				break;
			}

			uint8_t format = 0;
			if(message_size == 2) {
				format = this->rx_buffer.at(2);
				if(format > 1) {
					format = 0;
				}
			}

			char ipAddr[sizeof(sockaddr::sa_data)];
			memset(ipAddr, 0, sizeof(sockaddr::sa_data));
			bool res = this->getIpMacAddresses(NULL, ipAddr);

			if(!res) {
				UDBG("[Rainbow] WIFI_GET_IP_ADDRESS: Error while retreiving ip address, sending fake one 192.168.1.1");
				if(format == 0) {
					// string format
					this->tx_messages.push_back({ 13, static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS), 11, '1', '9', '2', '.', '1', '6', '8', '.', '1', '.', '1' });
				} else if(format == 1) {
					// bytes format
					this->tx_messages.push_back({ 5, static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS), 192,168,1,1 });
				}
				break;
			}

			if(format == 0) {
				// string format
				snprintf(
					ipAddr,
					sizeof(ipAddr),
					"%d.%d.%d.%d",
					static_cast<uint8_t>(ipAddr[2]),
					static_cast<uint8_t>(ipAddr[3]),
					static_cast<uint8_t>(ipAddr[4]),
					static_cast<uint8_t>(ipAddr[5])
				);
				uint8_t len = static_cast<uint8_t>(strlen(ipAddr));
				deque<uint8_t> message({
					static_cast<uint8_t>(2 + len),
					static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS),
					static_cast<uint8_t>(len)
				});
				message.insert(message.end(), ipAddr, ipAddr + len);
				this->tx_messages.push_back(std::move(message));
			} else if(format == 1) {
				// bytes format
				deque<uint8_t> message({
					1 + 4,
					static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS)
				});
				for(size_t i = 0; i < 4; i++) {
					message.push_back(static_cast<uint8_t>(ipAddr[i + 2]));
				}
				this->tx_messages.push_back(std::move(message));
			}
			break;
		}
		case toesp_cmds_t::WIFI_GET_MAC_ADDRESS:
		{
			UDBG("[Rainbow] ESP received command WIFI_GET_MAC_ADDRESS");

			uint8_t format = 0;
			if(message_size == 2) {
				format = this->rx_buffer.at(2);
				if(format > 1) {
					format = 0;
				}
			}

			char macAddr[18];
			memset(macAddr, 0, sizeof(macAddr));
			bool res = this->getIpMacAddresses(macAddr, NULL);

			if(!res) {
				UDBG("[Rainbow] WIFI_GET_MAC_ADDRESS: Error while retreiving mac address, sending fake one FF:FF:FF:FF:FF:FF");
				if(format == 0) {
					this->tx_messages.push_back({ 19, static_cast<uint8_t>(fromesp_cmds_t::MAC_ADDRESS), 17, 'F', 'F', ':', 'F', 'F', ':', 'F', 'F', ':', 'F', 'F', ':', 'F', 'F', ':', 'F', 'F' });
				} else {
					this->tx_messages.push_back({ 7, static_cast<uint8_t>(fromesp_cmds_t::MAC_ADDRESS), 255, 255, 255, 255, 255, 255 });
				}
				break;
			}

			if(format == 0) {
				// string format
				snprintf(
					macAddr,
					sizeof(macAddr),
					"%02X:%02X:%02X:%02X:%02X:%02X",
					static_cast<uint8_t>(macAddr[0]),
					static_cast<uint8_t>(macAddr[1]),
					static_cast<uint8_t>(macAddr[2]),
					static_cast<uint8_t>(macAddr[3]),
					static_cast<uint8_t>(macAddr[4]),
					static_cast<uint8_t>(macAddr[5])
				);
				deque<uint8_t> message({
					2 + 17,
					static_cast<uint8_t>(fromesp_cmds_t::MAC_ADDRESS),
					17
				});
				message.insert(message.end(), macAddr, macAddr + 17);
				this->tx_messages.push_back(std::move(message));
			} else if(format == 1) {
				// bytes format
				deque<uint8_t> message({
					7,
					static_cast<uint8_t>(fromesp_cmds_t::MAC_ADDRESS)
				});
				for(size_t i = 0; i < 6; i++) {
					message.push_back(static_cast<uint8_t>(macAddr[i]));
				}
				this->tx_messages.push_back(std::move(message));
			}
			break;
		}
		case toesp_cmds_t::WIFI_GET_CONFIG:
			UDBG("[Rainbow] ESP received command WIFI_GET_CONFIG");
			this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::WIFI_CONFIG), this->wifi_config });
			break;
		case toesp_cmds_t::WIFI_SET_CONFIG:
			UDBG("[Rainbow] ESP received command WIFI_SET_CONFIG");
			if(message_size != 2) {
				break;
			}
			this->wifi_config = this->rx_buffer.at(2) &
				(static_cast<uint8_t>(wifi_config_flags_t::WIFI_STATION_ENABLE) |
				 static_cast<uint8_t>(wifi_config_flags_t::ACCESS_POINT_ENABLE) |
				 static_cast<uint8_t>(wifi_config_flags_t::WEB_SERVER_ENABLE));
			break;
		case toesp_cmds_t::WIFI_CONNECT:
			UDBG("[Rainbow] ESP received command WIFI_CONNECT");
			UDBG("[Rainbow] WIFI_CONNECT has no use here");
			break;

			// PING CMDS
		case toesp_cmds_t::PING_START:
		{
			UDBG("[Rainbow] ESP received command PING_START");
			auto status = ping_start_status_t::MALFORMED;
			if(message_size >= 3 && message_size <= 67) {
				uint8_t length = rx_buffer[2];
				if(length > 0 && length <= 64 && (message_size == length + 2 || message_size == length + 3)) {
					string host(rx_buffer.begin() + 3, rx_buffer.begin() + 3 + length);
					uint8_t count = message_size == length + 3 ? rx_buffer.back() : 0;
					status = startPing(host, count, PingMode::Normal);
				}
			}
			tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::PING_STATUS), static_cast<uint8_t>(status) });
			break;
		}
		case toesp_cmds_t::PING_GET_RESULT:
		{
			UDBG("[Rainbow] ESP received command PING_GET_RESULT");
			auto status = message_size == 1 ? ping_status : ping_result_status_t::MALFORMED;
			auto id = static_cast<uint8_t>(fromesp_cmds_t::PING_RESULT);
			if(status == ping_result_status_t::DONE) {
				tx_messages.push_back({ 6, id, static_cast<uint8_t>(status), ping_min, ping_max, ping_avg, ping_lost });
			} else {
				tx_messages.push_back({ 2, id, static_cast<uint8_t>(status) });
			}
			break;
		}

		// AP CMDS

		// AP_GET_SSID command is not relevant here, so we'll just use fake data
		case toesp_cmds_t::AP_GET_SSID:
			UDBG("[Rainbow] ESP received command AP_GET_SSID");
			if((this->wifi_config & static_cast<uint8_t>(wifi_config_flags_t::ACCESS_POINT_ENABLE)) == static_cast<uint8_t>(wifi_config_flags_t::ACCESS_POINT_ENABLE)) {
				this->tx_messages.push_back({ 18, static_cast<uint8_t>(fromesp_cmds_t::SSID), 16, 'E', 'M', 'U', 'L', 'A', 'T', 'O', 'R', '_', 'A', 'P', '_', 'S', 'S', 'I', 'D' });
			} else {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::SSID) });
			}
			break;

			// AP_GET_IP_ADDRESS command will just return machine IP address
		case toesp_cmds_t::AP_GET_IP_ADDRESS:
		{
			UDBG("[Rainbow] ESP received command AP_GET_IP_ADDRESS");
			if((this->wifi_config & static_cast<uint8_t>(wifi_config_flags_t::ACCESS_POINT_ENABLE)) != static_cast<uint8_t>(wifi_config_flags_t::ACCESS_POINT_ENABLE)) {
				this->tx_messages.push_back({
					1,
					static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS)
				});
				break;
			}

			uint8_t format = 0;
			if(message_size == 2) {
				format = this->rx_buffer.at(2);
				if(format > 1) {
					format = 0;
				}
			}

			char ipAddr[sizeof(sockaddr::sa_data)];
			memset(ipAddr, 0, sizeof(sockaddr::sa_data));
			bool res = this->getIpMacAddresses(NULL, ipAddr);

			if(!res) {
				UDBG("[Rainbow] AP_GET_IP_ADDRESS: Error while retreiving ip address, sending fake one 127.0.0.1");
				if(format == 0) {
					this->tx_messages.push_back({ 11, static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS), 9, '1', '2', '7', '.', '0', '.', '0', '.', '1' });
				} else {
					this->tx_messages.push_back({ 5, static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS), 127, 0, 0, 1 });
				}
				break;
			}

			if(format == 0) {
				// string format
				snprintf(
					ipAddr,
					sizeof(ipAddr),
					"%d.%d.%d.%d",
					static_cast<uint8_t>(ipAddr[2]),
					static_cast<uint8_t>(ipAddr[3]),
					static_cast<uint8_t>(ipAddr[4]),
					static_cast<uint8_t>(ipAddr[5])
				);
				uint8_t len = static_cast<uint8_t>(strlen(ipAddr));
				deque<uint8_t> message({
					static_cast<uint8_t>(2 + len),
					static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS),
					static_cast<uint8_t>(len)
				});
				message.insert(message.end(), ipAddr, ipAddr + len);
				this->tx_messages.push_back(std::move(message));
			} else if(format == 1) {
				// bytes format
				deque<uint8_t> message({
					static_cast<uint8_t>(1 + 4),
					static_cast<uint8_t>(fromesp_cmds_t::IP_ADDRESS)
				});
				for(size_t i = 0; i < 4; i++) {
					message.push_back(static_cast<uint8_t>(ipAddr[i + 2]));
				}
				this->tx_messages.push_back(std::move(message));
			}
			break;
		}

		// RND CMDS

		case toesp_cmds_t::RND_GET_BYTE:
			UDBG("[Rainbow] ESP received command RND_GET_BYTE");
			this->tx_messages.push_back({
				2,
				static_cast<uint8_t>(fromesp_cmds_t::RND_BYTE),
				static_cast<uint8_t>(rand() % 256)
			});
			break;
		case toesp_cmds_t::RND_GET_BYTE_RANGE:
		{
			UDBG("[Rainbow] ESP received command RND_GET_BYTE_RANGE");
			if(message_size != 3) {
				this->tx_messages.push_back({
					2,
					static_cast<uint8_t>(fromesp_cmds_t::RND_BYTE),
					0
				});
				break;
			}
			int min_value = this->rx_buffer.at(2);
			int max_value = this->rx_buffer.at(3);
			if(min_value > max_value) {
				int const old_min_value = min_value;
				min_value = max_value;
				max_value = old_min_value;
			}
			int const range = max_value - min_value + 1;
			this->tx_messages.push_back({
				2,
				static_cast<uint8_t>(fromesp_cmds_t::RND_BYTE),
				static_cast<uint8_t>(min_value + (rand() % range))
			});
			break;
		}
		case toesp_cmds_t::RND_GET_WORD:
			UDBG("[Rainbow] ESP received command RND_GET_WORD");
			this->tx_messages.push_back({
				3,
				static_cast<uint8_t>(fromesp_cmds_t::RND_WORD),
				static_cast<uint8_t>(rand() % 256),
				static_cast<uint8_t>(rand() % 256)
			});
			break;
		case toesp_cmds_t::RND_GET_WORD_RANGE:
		{
			UDBG("[Rainbow] ESP received command RND_GET_WORD_RANGE");
			if(message_size != 5) {
				this->tx_messages.push_back({
					3,
					static_cast<uint8_t>(fromesp_cmds_t::RND_WORD),
					0,
					0
				});
				break;
			}
			int min_value = (static_cast<int>(this->rx_buffer.at(2)) << 8) + this->rx_buffer.at(3);
			int max_value = (static_cast<int>(this->rx_buffer.at(4)) << 8) + this->rx_buffer.at(5);
			if(min_value > max_value) {
				int const old_min_value = min_value;
				min_value = max_value;
				max_value = old_min_value;
			}
			int const range = max_value - min_value + 1;
			// rand() may only provide 15 bits (RAND_MAX == 32767 on Windows), so use two calls to build a full 16-bit value.
			int const random_word = ((rand() % 256) << 8) + (rand() % 256);
			int const rand_value = min_value + (random_word % range);
			this->tx_messages.push_back({
				3,
				static_cast<uint8_t>(fromesp_cmds_t::RND_WORD),
				static_cast<uint8_t>(rand_value >> 8),
				static_cast<uint8_t>(rand_value & 0xff)
			});
			break;
		}

		// SERVER CMDS

		case toesp_cmds_t::SERVER_GET_STATUS:
		{
			UDBG("[Rainbow] ESP received command SERVER_GET_STATUS");
			uint8_t status;
			switch(this->active_protocol) {
				case server_protocol_t::TCP:
					//TODO actually check connection state
					status = (this->tcp_socket != -1); // Considere server connection ok if we created a socket
					break;
				case server_protocol_t::TCP_SECURED:
					status = secureConnection && secureConnection->connected;
					break;
				case server_protocol_t::UDP:
				case server_protocol_t::UDP_POOL:
					status = (this->udp_socket != -1); // Considere server connection ok if we created a socket
					break;
				default:
					status = 0; // Unknown active protocol, connection certainly broken
			}

			this->tx_messages.push_back({
				2,
				static_cast<uint8_t>(fromesp_cmds_t::SERVER_STATUS),
				status
			});
			break;
		}
		case toesp_cmds_t::SERVER_GET_PING:
		{
			UDBG("[Rainbow] ESP received command SERVER_GET_PING");
			if(message_size > 2) {
				break;
			}
			auto status = startPing(server_settings_address, message_size == 2 ? rx_buffer[2] : 0, PingMode::Legacy);
			if(status == ping_start_status_t::BAD_HOST || status == ping_start_status_t::START_FAILED) {
				tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::SERVER_PING) });
			}
			break;
		}
		case toesp_cmds_t::SERVER_PING_START:
		{
			UDBG("[Rainbow] ESP received command SERVER_PING_START");
			auto status = ping_start_status_t::MALFORMED;
			if(message_size <= 2) {
				status = startPing(server_settings_address, message_size == 2 ? rx_buffer[2] : 0, PingMode::Normal);
			}
			tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::PING_STATUS), static_cast<uint8_t>(status) });
			break;
		}
		case toesp_cmds_t::SERVER_SET_PROTOCOL:
		{
			UDBG("[Rainbow] ESP received command SERVER_SET_PROTOCOL");
			if(message_size == 2) {
				server_protocol_t requested_protocol = static_cast<server_protocol_t>(this->rx_buffer.at(2));
				if(requested_protocol > server_protocol_t::UDP_POOL) {
					UDBG("[Rainbow] SERVER_SET_PROTOCOL: unknown protocol (" + std::to_string(static_cast<unsigned int>(requested_protocol)) + ")");
				} else {
					if(requested_protocol != active_protocol && (secureConnection || requested_protocol == server_protocol_t::TCP_SECURED)) {
						closeConnection();
					}
					this->active_protocol = requested_protocol;
				}
			}
			break;
		}
		case toesp_cmds_t::SERVER_GET_SETTINGS:
		{
			UDBG("[Rainbow] ESP received command SERVER_GET_SETTINGS");
			if(this->server_settings_address.empty() && this->server_settings_port == 0) {
				this->tx_messages.push_back({
					1,
					static_cast<uint8_t>(fromesp_cmds_t::SERVER_SETTINGS)
				});
			} else {
				deque<uint8_t> message({
					static_cast<uint8_t>(1 + 2 + 1 + this->server_settings_address.size()),
					static_cast<uint8_t>(fromesp_cmds_t::SERVER_SETTINGS),
					static_cast<uint8_t>(this->server_settings_port >> 8),
					static_cast<uint8_t>(this->server_settings_port & 0xff),
					static_cast<uint8_t>(this->server_settings_address.size())
				});
				message.insert(message.end(), this->server_settings_address.begin(), this->server_settings_address.end());
				this->tx_messages.push_back(std::move(message));
			}
			break;
		}
		case toesp_cmds_t::SERVER_SET_SETTINGS:
		{
			UDBG("[Rainbow] ESP received command SERVER_SET_SETTINGS");
			if(message_size == 1) {
				this->server_settings_port = 0;
				this->server_settings_address.clear();
				break;
			}
			if(message_size < 5) {
				break;
			}

			uint8_t const hostnameLength = this->rx_buffer.at(4);
			if(hostnameLength == 0 || hostnameLength > 64 || hostnameLength > message_size - 4) {
				break;
			}

			this->server_settings_port =
				(static_cast<uint16_t>(this->rx_buffer.at(2)) << 8) |
				static_cast<uint16_t>(this->rx_buffer.at(3));
			this->server_settings_address = string(this->rx_buffer.begin() + 5, this->rx_buffer.begin() + 5 + hostnameLength);
			break;
		}
		case toesp_cmds_t::SERVER_GET_SAVED_SETTINGS:
		{
			UDBG("[Rainbow] ESP received command SERVER_GET_SAVED_SETTINGS");
			if(this->default_server_settings_address.empty() && this->default_server_settings_port == 0) {
				this->tx_messages.push_back({
					1,
					static_cast<uint8_t>(fromesp_cmds_t::SERVER_SETTINGS)
				});
			} else {
				deque<uint8_t> message({
					static_cast<uint8_t>(1 + 2 + 1 + this->default_server_settings_address.size()),
					static_cast<uint8_t>(fromesp_cmds_t::SERVER_SETTINGS),
					static_cast<uint8_t>(this->default_server_settings_port >> 8),
					static_cast<uint8_t>(this->default_server_settings_port & 0xff),
					static_cast<uint8_t>(this->default_server_settings_address.size())
				});
				message.insert(message.end(), this->default_server_settings_address.begin(), this->default_server_settings_address.end());
				this->tx_messages.push_back(std::move(message));
			}
			break;
		}
		case toesp_cmds_t::SERVER_SET_SAVED_SETTINGS:
		{
			UDBG("[Rainbow] ESP received command SERVER_SET_SAVED_SETTINGS");
			if(message_size == 1) {
				this->default_server_settings_port = 0;
				this->default_server_settings_address.clear();
				break;
			}
			if(message_size < 5) {
				break;
			}

			uint8_t const hostnameLength = this->rx_buffer.at(4);
			if(hostnameLength == 0 || hostnameLength > 64 || hostnameLength > message_size - 4) {
				break;
			}
			bool validHostname = true;
			for(size_t i = 0; i < hostnameLength; ++i) {
				uint8_t const character = this->rx_buffer.at(5 + i);
				if(character == '\r' || character == '\n') {
					validHostname = false;
					break;
				}
			}
			if(!validHostname) {
				break;
			}

			this->default_server_settings_port =
				(static_cast<uint16_t>(this->rx_buffer.at(2)) << 8) |
				static_cast<uint16_t>(this->rx_buffer.at(3));
			this->default_server_settings_address = string(this->rx_buffer.begin() + 5, this->rx_buffer.begin() + 5 + hostnameLength);
			this->server_settings_port = this->default_server_settings_port;
			this->server_settings_address = this->default_server_settings_address;
			break;
		}
		case toesp_cmds_t::SERVER_RESTORE_SAVED_SETTINGS:
			UDBG("[Rainbow] ESP received command SERVER_RESTORE_SAVED_SETTINGS");
			this->server_settings_address = this->default_server_settings_address;
			this->server_settings_port = this->default_server_settings_port;
			break;
		case toesp_cmds_t::SERVER_CONNECT:
			UDBG("[Rainbow] ESP received command SERVER_CONNECT");
			this->openConnection();
			break;
		case toesp_cmds_t::SERVER_DISCONNECT:
			UDBG("[Rainbow] ESP received command SERVER_DISCONNECT");
			this->closeConnection();
			break;
		case toesp_cmds_t::SERVER_SEND_MSG:
		{
			UDBG("[Rainbow] ESP received command SERVER_SEND_MSG");
			uint8_t const payload_size = static_cast<const uint8_t>(this->rx_buffer.size() - 2);
			deque<uint8_t>::const_iterator payload_begin = this->rx_buffer.begin() + 2;
			deque<uint8_t>::const_iterator payload_end = payload_begin + payload_size;

			switch(this->active_protocol) {
				case server_protocol_t::TCP:
					this->sendTcpDataToServer(payload_begin, payload_end);
					break;
				case server_protocol_t::TCP_SECURED:
					if(secureConnection && payload_size) {
						// Bound queued writes during connection setup or backpressure.
						if(secureConnection->pending.size() >= 256) {
							closeConnection();
						} else {
							secureConnection->pending.emplace_back(payload_begin, payload_end);
						}
					}
					break;
				case server_protocol_t::UDP:
					this->sendUdpDatagramToServer(payload_begin, payload_end);
					break;
				default:
					UDBG("[Rainbow] ESP protocol (" + std::to_string(static_cast<unsigned int>(this->active_protocol)) + ") not implemented");
			};
			break;
		}

		// UDP ADDRESS POOL CMDS

		case toesp_cmds_t::UDP_ADDR_POOL_CLEAR:
			UDBG("[Rainbow] ESP received command UDP_ADDR_POOL_CLEAR");
			for(size_t i = 0; i < 16; i++) {
				this->ipAddressPool[i].ipAddress = "";
				this->ipAddressPool[i].port = 0;
			}
			break;

		case toesp_cmds_t::UDP_ADDR_POOL_ADD:
		{
			UDBG("[Rainbow] ESP received command UDP_ADDR_POOL_ADD");
			if(message_size < 10 || message_size > 19) {
				break;
			}
			uint8_t const ipLength = this->rx_buffer.at(4);
			if(ipLength > 15 || ipLength + 4 > message_size) {
				break;
			}

			uint16_t const port =
				(static_cast<uint16_t>(this->rx_buffer.at(2)) << 8) |
				static_cast<uint16_t>(this->rx_buffer.at(3));
			string const ipAddress(this->rx_buffer.begin() + 5, this->rx_buffer.begin() + 5 + ipLength);

			bool addressAlreadyPresent = false;
			for(size_t i = 0; i < 16; i++) {
				if(this->ipAddressPool[i].ipAddress == ipAddress && this->ipAddressPool[i].port == port) {
					addressAlreadyPresent = true;
					break;
				}
			}
			if(addressAlreadyPresent) {
				break;
			}

			for(size_t i = 0; i < 16; i++) {
				if(this->ipAddressPool[i].ipAddress == "") {
					this->ipAddressPool[i].ipAddress = ipAddress;
					this->ipAddressPool[i].port = port;
					break;
				}
			}

			break;
		}

		case toesp_cmds_t::UDP_ADDR_POOL_REMOVE:
		{
			UDBG("[Rainbow] ESP received command UDP_ADDR_POOL_REMOVE");
			if(message_size < 10 || message_size > 19) {
				break;
			}
			uint8_t const ipLength = this->rx_buffer.at(4);
			if(ipLength > 15 || ipLength + 4 > message_size) {
				break;
			}

			uint16_t const port =
				(static_cast<uint16_t>(this->rx_buffer.at(2)) << 8) |
				static_cast<uint16_t>(this->rx_buffer.at(3));
			string const ipAddress(this->rx_buffer.begin() + 5, this->rx_buffer.begin() + 5 + ipLength);

			for(size_t i = 0; i < 16; i++) {
				if(this->ipAddressPool[i].ipAddress == ipAddress && this->ipAddressPool[i].port == port) {
					this->ipAddressPool[i].ipAddress = "";
					this->ipAddressPool[i].port = 0;
					break;
				}
			}
			break;
		}

		case toesp_cmds_t::UDP_ADDR_POOL_SEND_MSG:
		{
			UDBG("[Rainbow] ESP received command UDP_ADDR_POOL_SEND_MSG");
			if(this->active_protocol == server_protocol_t::UDP_POOL) {
				uint8_t const payload_size = static_cast<const uint8_t>(this->rx_buffer.size() - 2);
				deque<uint8_t>::const_iterator payload_begin = this->rx_buffer.begin() + 2;
				deque<uint8_t>::const_iterator payload_end = payload_begin + payload_size;
				this->sendUdpDatagramToPool(payload_begin, payload_end);
			}
			break;
		}

		// NETWORK CMDS
		// network commands are not relevant here, so we'll just use test/fake data
		case toesp_cmds_t::NETWORK_SCAN:
		{
			UDBG("[Rainbow] ESP received command NETWORK_SCAN");
			bool const async = message_size >= 2 && this->rx_buffer.at(2) != 0;
#if RAINBOW_DEBUG_ESP >= 1
			bool const hidden = message_size == 3 && this->rx_buffer.at(3) != 0;
			UDBG("[Rainbow] NETWORK_SCAN mode: " + string(async ? "async" : "sync") + (hidden ? ", including hidden networks" : ""));
#endif

			// The emulated list is always ready. Like the firmware, an asynchronous scan does not send an immediate response.
			if(!async) {
				this->tx_messages.push_back({
					2,
					static_cast<uint8_t>(fromesp_cmds_t::NETWORK_SCAN_RESULT),
					NUM_FAKE_NETWORKS
				});
			}
			break;
		}
		case toesp_cmds_t::NETWORK_GET_SCAN_RESULT:
			UDBG("[Rainbow] ESP received command NETWORK_GET_SCAN_RESULT");
			this->tx_messages.push_back({
				2,
				static_cast<uint8_t>(fromesp_cmds_t::NETWORK_SCAN_RESULT),
				NUM_FAKE_NETWORKS
			});
			break;
		case toesp_cmds_t::NETWORK_GET_SCANNED_DETAILS:
			UDBG("[Rainbow] ESP received command NETWORK_GET_SCANNED_DETAILS");
			if(message_size == 2) {
				uint8_t const networkItem = this->rx_buffer.at(2);
				if(networkItem >= NUM_FAKE_NETWORKS) {
					this->tx_messages.push_back({
						1,
						static_cast<uint8_t>(fromesp_cmds_t::NETWORK_SCANNED_DETAILS)
					});
					break;
				}
				this->tx_messages.push_back({
					24,
					static_cast<uint8_t>(fromesp_cmds_t::NETWORK_SCANNED_DETAILS),
					4, // encryption type
					0x47, // RSSI
					0x01,0x00,0x00,0x00, // channel, little-endian
					0, // hidden?
					15, // SSID length
					'E', 'M', 'U', 'L', 'A', 'T', 'O', 'R', '_','S','S','I','D','_',static_cast<uint8_t>(networkItem + '0') // SSID
				});
			}
			break;
		case toesp_cmds_t::NETWORK_GET_REGISTERED:
			UDBG("[Rainbow] ESP received command NETWORK_GET_REGISTERED");
			if(message_size == 1) {
				this->tx_messages.push_back({
					NUM_NETWORKS + 1,
					static_cast<uint8_t>(fromesp_cmds_t::NETWORK_REGISTERED),
					static_cast<uint8_t>((this->networks[0].ssid != "") ? 1 : 0),
					static_cast<uint8_t>((this->networks[1].ssid != "") ? 1 : 0),
					static_cast<uint8_t>((this->networks[2].ssid != "") ? 1 : 0)
				});
			}
			break;
		case toesp_cmds_t::NETWORK_GET_REGISTERED_DETAILS:
			UDBG("[Rainbow] ESP received command NETWORK_GET_REGISTERED_DETAILS");
			if(message_size != 2) {
				this->tx_messages.push_back({
					1,
					static_cast<uint8_t>(fromesp_cmds_t::NETWORK_REGISTERED_DETAILS)
				});
				break;
			}
			{
				uint8_t const networkItem = this->rx_buffer.at(2);
				if(networkItem >= NUM_NETWORKS || this->networks[networkItem].ssid.empty()) {
					this->tx_messages.push_back({
						1,
						static_cast<uint8_t>(fromesp_cmds_t::NETWORK_REGISTERED_DETAILS)
					});
					break;
				}
				deque<uint8_t> message({
					static_cast<uint8_t>(2 + 1 + this->networks[networkItem].ssid.length() + 1 + this->networks[networkItem].pass.length()),
					static_cast<uint8_t>(fromesp_cmds_t::NETWORK_REGISTERED_DETAILS),
					static_cast<uint8_t>(this->networks[networkItem].active ? 1 : 0),
					static_cast<uint8_t>(this->networks[networkItem].ssid.length())
				});
				message.insert(message.end(), this->networks[networkItem].ssid.begin(), this->networks[networkItem].ssid.end());
				message.insert(message.end(), static_cast<const uint8_t>(this->networks[networkItem].pass.length()));
				message.insert(message.end(), this->networks[networkItem].pass.begin(), this->networks[networkItem].pass.end());
				this->tx_messages.push_back(std::move(message));
			}
			break;
		case toesp_cmds_t::NETWORK_REGISTER:
		{
			UDBG("[Rainbow] ESP received command NETWORK_REGISTER");
			if(message_size < 6) {
				break;
			}

			uint8_t const ssidLength = this->rx_buffer.at(4);
			if(ssidLength < 1 || ssidLength > SSID_MAX_LENGTH || 5 + ssidLength > message_size) {
				break;
			}
			bool validCharacters = true;
			for(size_t i = 0; i < ssidLength; ++i) {
				uint8_t const character = this->rx_buffer.at(5 + i);
				if(character < 0x20 || character > 0x7E) {
					validCharacters = false;
					break;
				}
			}
			if(!validCharacters) {
				break;
			}

			uint8_t const passLength = this->rx_buffer.at(5 + ssidLength);
			if((passLength != 0 && (passLength < 8 || passLength > PASS_MAX_LENGTH)) ||
				message_size != 5 + ssidLength + passLength) {
				break;
			}
			for(size_t i = 0; i < passLength; ++i) {
				uint8_t const character = this->rx_buffer.at(6 + ssidLength + i);
				if(character < 0x20 || character > 0x7E) {
					validCharacters = false;
					break;
				}
			}
			if(!validCharacters) {
				break;
			}

			uint8_t const networkItem = this->rx_buffer.at(2);
			if(networkItem >= NUM_NETWORKS) {
				break;
			}
			bool const networkActive = this->rx_buffer.at(3) != 0;
			if(networkActive) {
				for(size_t i = 0; i < NUM_NETWORKS; ++i) {
					this->networks[i].active = false;
				}
			}
			this->networks[networkItem].active = networkActive;
			this->networks[networkItem].ssid = string(this->rx_buffer.begin() + 5, this->rx_buffer.begin() + 5 + ssidLength);
			this->networks[networkItem].pass = string(this->rx_buffer.begin() + 6 + ssidLength, this->rx_buffer.begin() + 6 + ssidLength + passLength);
			break;
		}
		case toesp_cmds_t::NETWORK_UNREGISTER:
			UDBG("[Rainbow] ESP received command NETWORK_UNREGISTER");
			if(message_size == 2) {
				uint8_t const networkItem = this->rx_buffer.at(2);
				if(networkItem > NUM_NETWORKS - 1) break;
				this->networks[networkItem].ssid = "";
				this->networks[networkItem].pass = "";
				this->networks[networkItem].active = false;
			}
			break;
		case toesp_cmds_t::NETWORK_SET_ACTIVE:
			UDBG("[Rainbow] ESP received command NETWORK_SET_ACTIVE");
			if(message_size == 3) {
				uint8_t const networkItem = this->rx_buffer.at(2);
				if(networkItem > NUM_NETWORKS - 1) break;
				bool const networkActive = this->rx_buffer.at(3) == 0 ? false : true;
				UDBG("[Rainbow] ESP network " + std::to_string(networkItem) + " : " + (networkActive ? "active" : "inactive"));
				if(this->networks[networkItem].ssid == "") break;
				if(networkActive) {
					for(size_t i = 0; i < NUM_NETWORKS; ++i) {
						this->networks[i].active = false;
					}
				}
				this->networks[networkItem].active = networkActive;
			}
			break;

			// FILE CMDS

		case toesp_cmds_t::FILE_OPEN:
		{
			UDBG("[Rainbow] ESP received command FILE_OPEN");
			if(message_size >= 4) {
				uint8_t config = this->rx_buffer.at(2);
				FileConfig file_config(config);
				if(!file_config.isValid()) break;
				if(file_config.drive == RainbowFsTarget::SdCard && !isSdCardFilePresent) break;
				string filename;

				if(file_config.accessMode == FileAccessMode::Automatic) {
					uint8_t const path = this->rx_buffer.at(3);
					uint8_t const file = this->rx_buffer.at(4);
					if(path >= NUM_FILE_PATHS || file >= NUM_FILES) break;
					filename = getAutoFilename(path, file);
					this->working_file.autoPath = path;
					this->working_file.autoFile = file;
				} else {
					uint8_t const path_length = this->rx_buffer.at(3);
					if(path_length > message_size - 3) break;
					filename = string(this->rx_buffer.begin() + 4, this->rx_buffer.begin() + 4 + path_length);
					if(!RainbowFs::IsValidPath(filename)) break;
				}

				if(this->working_file.active && this->working_file.drive == file_config.drive &&
					this->working_file.accessMode == file_config.accessMode && this->working_file.path == filename) {
					this->working_file.offset = 0;
					break;
				}
				if(this->working_file.active) {
					saveFileSystem(this->working_file.drive, this->fsPath + (this->working_file.drive == RainbowFsTarget::EspFlash ? ".esp.fs" : ".sd.fs"));
				}

				RainbowFsImage& image = getFileSystem(file_config.drive);
				if(image.FindFile(filename) == nullptr) {
					image.files.push_back({ filename, {} });
					markFileSystemDirty(file_config.drive);
				}
				this->working_file.active = true;
				this->working_file.drive = file_config.drive;
				this->working_file.accessMode = file_config.accessMode;
				this->working_file.path = filename;
				this->working_file.offset = 0;
			}
			break;
		}
		case toesp_cmds_t::FILE_CLOSE:
			UDBG("[Rainbow] ESP received command FILE_CLOSE");
			if(this->working_file.active) saveFileSystem(this->working_file.drive, this->fsPath + (this->working_file.drive == RainbowFsTarget::EspFlash ? ".esp.fs" : ".sd.fs"));
			this->working_file.active = false;
			this->working_file.path.clear();
			break;
		case toesp_cmds_t::FILE_STATUS:
		{
			UDBG("[Rainbow] ESP received command FILE_STATUS");

			if(this->working_file.active == false) {
				this->tx_messages.push_back({
					2,
					static_cast<uint8_t>(fromesp_cmds_t::FILE_STATUS),
					0
					});
			} else {
				if(this->working_file.accessMode == FileAccessMode::Automatic) {
					this->tx_messages.push_back({
						5,
						static_cast<uint8_t>(fromesp_cmds_t::FILE_STATUS),
						1,
						encodeFileConfig(this->working_file.accessMode, this->working_file.drive),
						this->working_file.autoPath,
						this->working_file.autoFile,
						});
				} else {
					const RainbowFsFile* file = this->GetWorkingFile();
					if(file == nullptr) {
						this->working_file.active = false;
						this->tx_messages.push_back({
							2,
							static_cast<uint8_t>(fromesp_cmds_t::FILE_STATUS),
							0
						});
						break;
					}
					string filename = file->path;
					deque<uint8_t> message({
						static_cast<uint8_t>(4 + filename.size()),
						static_cast<uint8_t>(fromesp_cmds_t::FILE_STATUS),
						1,
						encodeFileConfig(this->working_file.accessMode, this->working_file.drive),
						static_cast<uint8_t>(filename.size()),
						});
					message.insert(message.end(), filename.begin(), filename.end());
					this->tx_messages.push_back(std::move(message));
				}
			}
			break;
		}
		case toesp_cmds_t::FILE_EXISTS:
		{
			UDBG("[Rainbow] ESP received command FILE_EXISTS");

			if(message_size < 4) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_EXISTS), 0 });
				break;
			}
			uint8_t config = this->rx_buffer.at(2);
			FileConfig file_config(config);
			if(!file_config.isValid()) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_EXISTS), 0 });
				break;
			}
			string filename;
			bool exists = false;

			if(file_config.accessMode == FileAccessMode::Automatic) {
				uint8_t const path = this->rx_buffer.at(3);
				uint8_t const file = this->rx_buffer.at(4);
				if(path < NUM_FILE_PATHS && file < NUM_FILES) filename = getAutoFilename(path, file);
			} else {
				uint8_t const path_length = this->rx_buffer.at(3);
				if(path_length <= message_size - 3) filename = string(this->rx_buffer.begin() + 4, this->rx_buffer.begin() + 4 + path_length);
				if(filename != "/" && !RainbowFs::IsValidPath(filename)) filename.clear();
			}

			if(!filename.empty()) {
				exists = findFile(file_config.drive, filename) != nullptr || findPath(file_config.drive, filename);
			}

			this->tx_messages.push_back({
				2,
				static_cast<uint8_t>(fromesp_cmds_t::FILE_EXISTS),
				static_cast<uint8_t>(exists ? 1 : 0)
			});
			break;
		}
		case toesp_cmds_t::FILE_DELETE:
		{
			UDBG("[Rainbow] ESP received command FILE_DELETE");

			if(message_size < 4) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_DELETE), static_cast<uint8_t>(file_delete_results_t::MALFORMED_MESSAGE) });
				break;
			}
			uint8_t config = this->rx_buffer.at(2);
			FileConfig file_config(config);
			if(!file_config.isValid()) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_DELETE), static_cast<uint8_t>(file_delete_results_t::MALFORMED_MESSAGE) });
				break;
			}
			string filename;

			if(file_config.accessMode == FileAccessMode::Automatic) {
				uint8_t const path = this->rx_buffer.at(3);
				uint8_t const file = this->rx_buffer.at(4);
				if(path < NUM_FILE_PATHS && file < NUM_FILES) {
					filename = getAutoFilename(path, file);
				} else {
					// Invalid path or file
					this->tx_messages.push_back({
						2,
						static_cast<uint8_t>(fromesp_cmds_t::FILE_DELETE),
						static_cast<uint8_t>(file_delete_results_t::INVALID_PATH_OR_FILE)
					});
					break;
				}
			} else {
				uint8_t const path_length = this->rx_buffer.at(3);
				if(path_length > message_size - 3) break;
				filename = string(this->rx_buffer.begin() + 4, this->rx_buffer.begin() + 4 + path_length);
				if(!RainbowFs::IsValidPath(filename)) {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_DELETE), static_cast<uint8_t>(file_delete_results_t::INVALID_PATH_OR_FILE) });
					break;
				}
			}

			if(findFile(file_config.drive, filename) == nullptr) {
				// File does not exist
				this->tx_messages.push_back({
					2,
					static_cast<uint8_t>(fromesp_cmds_t::FILE_DELETE),
					static_cast<uint8_t>(file_delete_results_t::FILE_NOT_FOUND)
					});
				break;
			} else {
				if(this->working_file.active && this->working_file.drive == file_config.drive && this->working_file.path == filename) {
					this->working_file.active = false;
					this->working_file.path.clear();
				}
				getFileSystem(file_config.drive).RemoveFile(filename);
				markFileSystemDirty(file_config.drive);
				saveFileSystem(file_config.drive, this->fsPath + (file_config.drive == RainbowFsTarget::EspFlash ? ".esp.fs" : ".sd.fs"));
			}

			this->tx_messages.push_back({
				2,
				static_cast<uint8_t>(fromesp_cmds_t::FILE_DELETE),
				static_cast<uint8_t>(file_delete_results_t::SUCCESS)
				});

			break;
		}
		case toesp_cmds_t::FILE_SET_CUR:
			UDBG("[Rainbow] ESP received command FILE_SET_CUR");
			if(message_size >= 2 && message_size <= 5) {
				if(this->working_file.active) {
					this->working_file.offset = this->rx_buffer.at(2);
					if(message_size >= 3) this->working_file.offset += static_cast<uint32_t>(this->rx_buffer.at(3)) << 8;
					if(message_size >= 4) this->working_file.offset += static_cast<uint32_t>(this->rx_buffer.at(4)) << 16;
					if(message_size == 5) this->working_file.offset += static_cast<uint32_t>(this->rx_buffer.at(5)) << 24;
					RainbowFsFile* file = this->GetWorkingFile();
					if(file != nullptr && this->working_file.offset > file->data.size()) {
						file->data.resize(this->working_file.offset, 0);
						markFileSystemDirty(this->working_file.drive);
					}
				}
			}
			break;
		case toesp_cmds_t::FILE_READ:
			UDBG("[Rainbow] ESP received command FILE_READ");
			if(message_size != 2) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_DATA), 0 });
			} else {
				if(this->working_file.active) {
					uint8_t const n = this->rx_buffer.at(2) <= 253 ? this->rx_buffer.at(2) : 253;
					this->working_file.offset += this->readFile(n);
					UDBG("[Rainbow] ESP working file offset: " + std::to_string(this->working_file.offset) + "(" + toHex(this->working_file.offset) + ")");
					/*UDBG("file size: %lu bytes\n", this->esp_files[this->working_path_auto][this->working_file_auto].size());
					if (this->working_file.offset > this->esp_files[this->working_path_auto][this->working_file_auto].size()) {
						this->working_file.offset = this->esp_files[this->working_path_auto][this->working_file_auto].size();
					}*/
				} else {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_DATA), 0 });
				}
			}
			break;
		case toesp_cmds_t::FILE_WRITE:
			UDBG("[Rainbow] ESP received command FILE_WRITE");
			if(message_size >= 2 && this->working_file.active) {
				this->writeFile(this->rx_buffer.begin() + 2, this->rx_buffer.begin() + message_size + 1);
				this->working_file.offset += message_size - 1;
			}
			break;
		case toesp_cmds_t::FILE_APPEND:
			UDBG("[Rainbow] ESP received command FILE_APPEND");
			if(message_size >= 2 && this->working_file.active) {
				this->appendFile(this->rx_buffer.begin() + 2, this->rx_buffer.begin() + message_size + 1);
			}
			break;
		case toesp_cmds_t::FILE_COUNT:
		{
			UDBG("[Rainbow] ESP received command FILE_COUNT");

			if(message_size < 2) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT), 0 });
				break;
			}
			uint8_t config = this->rx_buffer.at(2);
			FileConfig file_config(config);
			if(!file_config.isValid()) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT), 0 });
				break;
			}

			if(file_config.accessMode == FileAccessMode::Automatic) {
				if(message_size != 3) {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT), 0 });
				} else {
					uint8_t const path = this->rx_buffer.at(3);
					if(path >= NUM_FILE_PATHS) {
						this->tx_messages.push_back({
							2,
							static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT),
							0
						});
					} else {
						uint8_t nb_files = 0;

						for(uint8_t file = 0; file < NUM_FILES; ++file) {
							string filename = getAutoFilename(path, file);
							if(findFile(file_config.drive, filename) != nullptr) nb_files++;
						}

						this->tx_messages.push_back({
							2,
							static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT),
							nb_files
						});
						UDBG("[Rainbow] ESP " + std::to_string(nb_files) + " files found in path " + std::to_string(path));
					}
				}
			} else {
				if(message_size < 4) {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT), 0 });
					break;
				}
				uint8_t pathLength = this->rx_buffer.at(3);
				if(pathLength > message_size - 3) {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT), 0 });
					break;
				}
				string path(this->rx_buffer.begin() + 4, this->rx_buffer.begin() + 4 + pathLength);
				if(path != "/" && !RainbowFs::IsValidPath(path)) {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT), 0 });
					break;
				}
				vector<DirectoryItem> files = GetDirectoryItems(getFileSystem(file_config.drive), path, 0);
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_COUNT), static_cast<uint8_t>(min<size_t>(files.size(), 255)) });
			}

			break;
		}case toesp_cmds_t::FILE_GET_LIST:
		{
			UDBG("[Rainbow] ESP received command FILE_GET_LIST");

			if(message_size < 2) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST), 0 });
				break;
			}
			uint8_t config = this->rx_buffer.at(2);
			FileConfig file_config(config);
			if(!file_config.isValid()) {
				this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST), 0 });
				break;
			}

			if(file_config.accessMode == FileAccessMode::Automatic) {
				if(message_size == 3 || message_size == 5) {
					vector<uint8_t> existing_files;
					uint8_t const path = this->rx_buffer.at(3);
					if(path >= NUM_FILE_PATHS) {
						this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST), 0 });
						break;
					}
					uint8_t page_size = NUM_FILES;
					uint8_t current_page = 0;
					if(message_size == 5) {
						page_size = min<uint8_t>(this->rx_buffer.at(4), NUM_FILES);
						current_page = this->rx_buffer.at(5);
					}
					uint8_t page_start = current_page * page_size;
					uint8_t page_end = current_page * page_size + page_size;
					uint8_t nb_files = 0;

					for(uint8_t file = 0; file < NUM_FILES; ++file) {
						string filename = getAutoFilename(path, file);
						if(findFile(file_config.drive, filename) != nullptr) nb_files++;
					}

					if(page_end > nb_files) {
						page_end = nb_files;
					}

					nb_files = 0;
					for(uint8_t file = 0; file < NUM_FILES; ++file) {
						string filename = getAutoFilename(path, file);
						if(findFile(file_config.drive, filename) != nullptr) {
							if(nb_files >= page_start && nb_files < page_end) {
								existing_files.push_back(file);
							}
							nb_files++;
						}
						if(nb_files >= page_end) break;
					}

					deque<uint8_t> message({
						static_cast<uint8_t>(existing_files.size() + 2),
						static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST),
						static_cast<uint8_t>(existing_files.size())
						});
					message.insert(message.end(), existing_files.begin(), existing_files.end());
					this->tx_messages.push_back(std::move(message));
				} else {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST), 0 });
				}
			} else {
				if(message_size < 5) {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST), 0 });
					break;
				}
				uint8_t fileTypes = this->rx_buffer.at(3);
				uint8_t pathLength = this->rx_buffer.at(4);
				if(fileTypes > 2 || pathLength > message_size - 4) {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST), 0 });
					break;
				}
				string path(this->rx_buffer.begin() + 5, this->rx_buffer.begin() + 5 + pathLength);
				if(path != "/" && !RainbowFs::IsValidPath(path)) {
					this->tx_messages.push_back({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST), 0 });
					break;
				}
				uint8_t pageSize = 12;
				uint8_t currentPage = 0;
				if(message_size == static_cast<uint8_t>(4 + pathLength + 2)) {
					pageSize = min<uint8_t>(this->rx_buffer.at(5 + pathLength), 12);
					currentPage = this->rx_buffer.at(6 + pathLength);
				}
				vector<DirectoryItem> items = GetDirectoryItems(getFileSystem(file_config.drive), path, fileTypes);
				size_t pageStart = static_cast<size_t>(pageSize) * currentPage;
				size_t pageEnd = min(pageStart + pageSize, items.size());
				deque<uint8_t> response({ 2, static_cast<uint8_t>(fromesp_cmds_t::FILE_LIST), 0 });
				for(size_t index = pageStart; index < pageEnd; index++) {
					const DirectoryItem& item = items[index];
					if(response.size() + item.name.size() + 1 > 256) break;
					response.push_back(static_cast<uint8_t>(item.name.size()) | (item.folder ? 0x80 : 0));
					response.insert(response.end(), item.name.begin(), item.name.end());
					response[0] = static_cast<uint8_t>(response[0] + item.name.size() + 1);
					response[2]++;
				}
				this->tx_messages.push_back(std::move(response));
			}
			break;
		}
		case toesp_cmds_t::FILE_GET_FREE_ID:
			UDBG("[Rainbow] ESP received command FILE_GET_FREE_ID");
			if(message_size != 3) {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::FILE_ID) });
			} else {
				uint8_t const driveValue = this->rx_buffer.at(2);
				uint8_t const path = this->rx_buffer.at(3);
				if(driveValue > 1 || path >= NUM_FILE_PATHS) {
					this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::FILE_ID) });
					break;
				}
				RainbowFsTarget drive = driveValue == 0 ? RainbowFsTarget::EspFlash : RainbowFsTarget::SdCard;
				uint8_t i;

				for(i = 0; i < NUM_FILES; ++i) {
					string filename = getAutoFilename(path, i);
					if(findFile(drive, filename) == nullptr) break;
				}

				if(i != NUM_FILES) {
					// Free file ID found
					this->tx_messages.push_back({
						2,
						static_cast<uint8_t>(fromesp_cmds_t::FILE_ID),
						i,
						});
				} else {
					// Free file ID not found
					this->tx_messages.push_back({
						1,
						static_cast<uint8_t>(fromesp_cmds_t::FILE_ID)
						});
				}
			}
			break;
		case toesp_cmds_t::FILE_GET_FS_INFO:
		{
			UDBG("[Rainbow] ESP received command FILE_GET_FS_INFO");
			if(message_size != 2) {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::FILE_FS_INFO) });
				break;
			}
			uint8_t config = this->rx_buffer.at(2);
			FileConfig file_config(config);
			if(!file_config.isValid()) {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::FILE_FS_INFO) });
				break;
			}
			uint64_t free = 0;
			uint64_t used = 0;
			uint8_t free_pct = 0;
			uint8_t used_pct = 0;
			if(file_config.drive == RainbowFsTarget::EspFlash) {

				used = min<uint64_t>(getFileSystem(RainbowFsTarget::EspFlash).GetUsedSize(), ESP_FLASH_SIZE);

				free = ESP_FLASH_SIZE - used;
				free_pct = ((ESP_FLASH_SIZE - used) * 100) / ESP_FLASH_SIZE;
				used_pct = 100 - free_pct; // (used * 100) / ESP_FLASH_SIZE;

				this->tx_messages.push_back({
					27,
					static_cast<uint8_t>(fromesp_cmds_t::FILE_FS_INFO),
					(ESP_FLASH_SIZE >> 56) & 0xff,
					(ESP_FLASH_SIZE >> 48) & 0xff,
					(ESP_FLASH_SIZE >> 40) & 0xff,
					(ESP_FLASH_SIZE >> 32) & 0xff,
					(ESP_FLASH_SIZE >> 24) & 0xff,
					(ESP_FLASH_SIZE >> 16) & 0xff,
					(ESP_FLASH_SIZE >> 8) & 0xff,
					(ESP_FLASH_SIZE) & 0xff,
					static_cast<uint8_t>((free >> 56) & 0xff),
					static_cast<uint8_t>((free >> 48) & 0xff),
					static_cast<uint8_t>((free >> 40) & 0xff),
					static_cast<uint8_t>((free >> 32) & 0xff),
					static_cast<uint8_t>((free >> 24) & 0xff),
					static_cast<uint8_t>((free >> 16) & 0xff),
					static_cast<uint8_t>((free >> 8) & 0xff),
					static_cast<uint8_t>((free) & 0xff),
					free_pct,
					static_cast<uint8_t>((used >> 56) & 0xff),
					static_cast<uint8_t>((used >> 48) & 0xff),
					static_cast<uint8_t>((used >> 40) & 0xff),
					static_cast<uint8_t>((used >> 32) & 0xff),
					static_cast<uint8_t>((used >> 24) & 0xff),
					static_cast<uint8_t>((used >> 16) & 0xff),
					static_cast<uint8_t>((used >> 8) & 0xff),
					static_cast<uint8_t>((used) & 0xff),
					used_pct
				});
				break;
			} else if(file_config.drive == RainbowFsTarget::SdCard) {
				if(isSdCardFilePresent) {

					used = min<uint64_t>(getFileSystem(RainbowFsTarget::SdCard).GetUsedSize(), SD_CARD_SIZE);

					free = SD_CARD_SIZE - used;
					free_pct = ((SD_CARD_SIZE - used) * 100) / SD_CARD_SIZE;
					used_pct = 100 - free_pct; // (used * 100) / SD_CARD_SIZE;

					this->tx_messages.push_back({
						27,
						static_cast<uint8_t>(fromesp_cmds_t::FILE_FS_INFO),
						(SD_CARD_SIZE >> 56) & 0xff,
						(SD_CARD_SIZE >> 48) & 0xff,
						(SD_CARD_SIZE >> 40) & 0xff,
						(SD_CARD_SIZE >> 32) & 0xff,
						(SD_CARD_SIZE >> 24) & 0xff,
						(SD_CARD_SIZE >> 16) & 0xff,
						(SD_CARD_SIZE >> 8) & 0xff,
						(SD_CARD_SIZE) & 0xff,
						static_cast<uint8_t>((free >> 56) & 0xff),
						static_cast<uint8_t>((free >> 48) & 0xff),
						static_cast<uint8_t>((free >> 40) & 0xff),
						static_cast<uint8_t>((free >> 32) & 0xff),
						static_cast<uint8_t>((free >> 24) & 0xff),
						static_cast<uint8_t>((free >> 16) & 0xff),
						static_cast<uint8_t>((free >> 8) & 0xff),
						static_cast<uint8_t>((free) & 0xff),
						free_pct,
						static_cast<uint8_t>((used >> 56) & 0xff),
						static_cast<uint8_t>((used >> 48) & 0xff),
						static_cast<uint8_t>((used >> 40) & 0xff),
						static_cast<uint8_t>((used >> 32) & 0xff),
						static_cast<uint8_t>((used >> 24) & 0xff),
						static_cast<uint8_t>((used >> 16) & 0xff),
						static_cast<uint8_t>((used >> 8) & 0xff),
						static_cast<uint8_t>((used) & 0xff),
						used_pct
					});
					break;
				}
			}
			this->tx_messages.push_back({
				1,
				static_cast<uint8_t>(fromesp_cmds_t::FILE_FS_INFO)
			});
			break;
		}
		case toesp_cmds_t::FILE_GET_INFO:
		{
			UDBG("[Rainbow] ESP received command FILE_GET_INFO");

			if(message_size < 4) {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::FILE_INFO) });
				break;
			}
			uint8_t config = this->rx_buffer.at(2);
			FileConfig file_config(config);
			if(!file_config.isValid()) {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::FILE_INFO) });
				break;
			}
			if(file_config.drive == RainbowFsTarget::SdCard && !isSdCardFilePresent) {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::FILE_INFO) });
				break;
			}
			string filename;

			if(file_config.accessMode == FileAccessMode::Automatic) {
				uint8_t const path = this->rx_buffer.at(3);
				uint8_t const file = this->rx_buffer.at(4);
				if(path < NUM_FILE_PATHS && file < NUM_FILES) filename = getAutoFilename(path, file);
			} else {
				uint8_t pathLength = this->rx_buffer.at(3);
				if(pathLength <= message_size - 3) filename.assign(this->rx_buffer.begin() + 4, this->rx_buffer.begin() + 4 + pathLength);
				if(!RainbowFs::IsValidPath(filename)) filename.clear();
			}

			RainbowFsFile* file = filename.empty() ? nullptr : findFile(file_config.drive, filename);
			if(file == nullptr) {
				this->tx_messages.push_back({ 1, static_cast<uint8_t>(fromesp_cmds_t::FILE_INFO) });
				break;
			}
			uint32_t file_crc32 = CalcCRC32(0L, file->data.data(), static_cast<uint32>(file->data.size()));
			size_t file_size = file->data.size();
			this->tx_messages.push_back({
				9, static_cast<uint8_t>(fromesp_cmds_t::FILE_INFO),
				static_cast<uint8_t>((file_crc32 >> 24) & 0xff), static_cast<uint8_t>((file_crc32 >> 16) & 0xff),
				static_cast<uint8_t>((file_crc32 >> 8) & 0xff), static_cast<uint8_t>(file_crc32 & 0xff),
				static_cast<uint8_t>((file_size >> 24) & 0xff), static_cast<uint8_t>((file_size >> 16) & 0xff),
				static_cast<uint8_t>((file_size >> 8) & 0xff), static_cast<uint8_t>(file_size & 0xff)
			});

			break;
		}
		case toesp_cmds_t::FILE_DOWNLOAD:
		{
			UDBG("[Rainbow] ESP received command FILE_DOWNLOAD");

			string filename;

			if(message_size < 6) {
				sendDownloadResult(file_download_results_t::MALFORMED_MESSAGE);
				break;
			}

			uint8_t const urlLength = this->rx_buffer.at(3);
			if(urlLength > message_size - 3) {
				sendDownloadResult(file_download_results_t::MALFORMED_MESSAGE);
				break;
			}

			uint8_t config = this->rx_buffer.at(2);
			FileConfig file_config(config);

			if(!file_config.isValid()) {
				sendDownloadResult(file_download_results_t::MALFORMED_MESSAGE);
				break;
			}

			if(file_config.accessMode == FileAccessMode::Automatic) { // auto mode
				if(message_size < urlLength + 5) {
					sendDownloadResult(file_download_results_t::MALFORMED_MESSAGE);
					break;
				}

				uint8_t const path = this->rx_buffer.at(static_cast<uint8_t>(4 + urlLength));
				uint8_t const file = this->rx_buffer.at(static_cast<uint8_t>(4 + 1 + urlLength));

				if(path >= NUM_FILE_PATHS || file >= NUM_FILES) {
					// Invalid path / file
					UDBG("[Rainbow] Invalid path/file (" + std::to_string(path) + "/" + std::to_string(file) + ")");
					sendDownloadResult(file_download_results_t::INVALID_DESTINATION);
					break;
				}

				filename = getAutoFilename(path, file);
			} else { // manual mode

				if(message_size < urlLength + 4) {
					sendDownloadResult(file_download_results_t::MALFORMED_MESSAGE);
					break;
				}

				// get destination
				uint8_t const filenameLength = this->rx_buffer.at(4 + urlLength);
				if(filenameLength > message_size - (4 + urlLength) || filenameLength > MANUAL_MAX_PATH_LENGTH) {
					sendDownloadResult(file_download_results_t::MALFORMED_MESSAGE);
					break;
				}

				filename.assign(this->rx_buffer.begin() + 5 + urlLength, this->rx_buffer.begin() + 5 + urlLength + filenameLength);
				if(!RainbowFs::IsValidPath(filename)) {
					UDBG("[Rainbow] Invalid filename: " + filename);
					sendDownloadResult(file_download_results_t::INVALID_DESTINATION);
					break;
				}
			}

			// Validate url
			string const url(this->rx_buffer.begin() + 4, this->rx_buffer.begin() + 4 + urlLength);
			if(url.find('\0') != string::npos || (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0)) {
				sendDownloadResult(file_download_results_t::UNKNOWN_OR_UNSUPPORTED_PROTOCOL);
				break;
			}

			startDownload(url, file_config.drive, filename);
			break;
		}
		case toesp_cmds_t::FILE_FORMAT:
			UDBG("[Rainbow] ESP received command FILE_FORMAT");
			if(message_size == 2) {
				FileConfig file_config(rx_buffer.at(2));
				if(!file_config.isValid()) break;
				if(file_config.drive == RainbowFsTarget::SdCard && !isSdCardFilePresent) break;
				getFileSystem(file_config.drive).Clear();
				if(this->working_file.active && this->working_file.drive == file_config.drive) {
					this->working_file.active = false;
					this->working_file.path.clear();
				}
				markFileSystemDirty(file_config.drive);
				saveFileSystem(file_config.drive, this->fsPath + (file_config.drive == RainbowFsTarget::EspFlash ? ".esp.fs" : ".sd.fs"));
			}
			break;
		default:
			UDBG("[Rainbow] ESP received unknown message " + toHex(this->rx_buffer.at(1)));
			break;
	};

	// Remove processed message
	this->rx_buffer.clear();
}

uint8_t RainbowEsp::encodeFileConfig(FileAccessMode accessMode, RainbowFsTarget drive) const
{
	return (accessMode == FileAccessMode::Manual ? 1 : 0) | (drive == RainbowFsTarget::SdCard ? 2 : 0);
}

RainbowFsImage& RainbowEsp::getFileSystem(RainbowFsTarget drive)
{
	return this->fileSystems[static_cast<uint8_t>(drive)];
}

const RainbowFsImage& RainbowEsp::getFileSystem(RainbowFsTarget drive) const
{
	return this->fileSystems[static_cast<uint8_t>(drive)];
}

RainbowFsFile* RainbowEsp::findFile(RainbowFsTarget drive, const string& filename)
{
	return getFileSystem(drive).FindFile(filename);
}

const RainbowFsFile* RainbowEsp::findFile(RainbowFsTarget drive, const string& filename) const
{
	return getFileSystem(drive).FindFile(filename);
}

bool RainbowEsp::findPath(RainbowFsTarget drive, const string& path) const
{
	return getFileSystem(drive).HasDirectory(path);
}

string RainbowEsp::getAutoFilename(uint8_t path, uint8_t file)
{
	return "/" + dir_names[path] + "/file" + std::to_string(file) + ".bin";
}

uint8_t RainbowEsp::readFile(uint8_t n)
{
	const RainbowFsFile* file = this->GetWorkingFile();
	if(file == nullptr) {
		this->working_file.active = false;
		this->tx_messages.push_back({
			2,
			static_cast<uint8_t>(fromesp_cmds_t::FILE_DATA),
			0
		});
		return 0;
	}

	// Get data range
	vector<uint8_t>::const_iterator data_begin;
	vector<uint8_t>::const_iterator data_end;
	if(this->working_file.offset >= file->data.size()) {
		data_begin = file->data.end();
		data_end = data_begin;
	} else {
		data_begin = file->data.begin() + this->working_file.offset;
		data_end = file->data.begin() + min(static_cast<vector<uint8_t>::size_type>(this->working_file.offset) + n, file->data.size());
	}
	vector<uint8_t>::size_type const data_size = data_end - data_begin;

	// Write response
	deque<uint8_t> message({
		static_cast<uint8_t>(data_size + 2),
		static_cast<uint8_t>(fromesp_cmds_t::FILE_DATA),
		static_cast<uint8_t>(data_size)
	});
	message.insert(message.end(), data_begin, data_end);
	this->tx_messages.push_back(std::move(message));
	return static_cast<uint8_t>(data_size);
}

template<class I>
void RainbowEsp::writeFile(I data_begin, I data_end)
{
	if(this->working_file.active == false) {
		return;
	}

	RainbowFsFile* file = this->GetWorkingFile();
	if(file == nullptr) {
		this->working_file.active = false;
		return;
	}

	auto const data_size = data_end - data_begin;
	uint32_t const offset_end = this->working_file.offset + data_size;
	if(offset_end > file->data.size()) {
		file->data.resize(offset_end, 0);
	}

	for(vector<uint8_t>::size_type i = this->working_file.offset; i < offset_end; ++i) {
		file->data[i] = *data_begin;
		++data_begin;
	}
	markFileSystemDirty(this->working_file.drive);
}

template<class I>
void RainbowEsp::appendFile(I data_begin, I data_end)
{
	if(this->working_file.active == false) {
		return;
	}

	RainbowFsFile* file = this->GetWorkingFile();
	if(file == nullptr) {
		this->working_file.active = false;
		return;
	}

	auto const data_size = data_end - data_begin;
	size_t file_size = file->data.size();
	size_t const offset_end = file_size + data_size;
	file->data.resize(offset_end, 0);

	for(vector<uint8_t>::size_type i = file_size; i < offset_end; ++i) {
		file->data[i] = *data_begin;
		++data_begin;
	}
	markFileSystemDirty(this->working_file.drive);
}

void RainbowEsp::loadFileSystems()
{
	loadFileSystem(RainbowFsTarget::EspFlash, ESP_FLASH_SIZE, this->fsPath + ".esp.fs");
	loadFileSystem(RainbowFsTarget::SdCard, SD_CARD_SIZE, this->fsPath + ".sd.fs");
}

void RainbowEsp::loadFileSystem(RainbowFsTarget drive, uint64_t driveSize, string fsname)
{
	string error;
	if(!RainbowFs::Load(fsname, drive, driveSize, getFileSystem(drive), error)) {
		rainbowLog("[Rainbow] Could not load file system image '" + fsname + "': " + error);
		return;
	}
	this->fileSystemsDirty[static_cast<uint8_t>(drive)] = false;
	if(drive == RainbowFsTarget::EspFlash) isEspFlashFilePresent = true;
	else isSdCardFilePresent = true;
}

void RainbowEsp::saveFileSystems()
{
	saveFileSystem(RainbowFsTarget::EspFlash, this->fsPath + ".esp.fs");
	saveFileSystem(RainbowFsTarget::SdCard, this->fsPath + ".sd.fs");
}

bool RainbowEsp::saveFileSystem(RainbowFsTarget drive, string fsname, bool force)
{
	uint8_t index = static_cast<uint8_t>(drive);
	if(!force && !this->fileSystemsDirty[index]) return true;
	string error;
	if(!RainbowFs::Save(fsname, getFileSystem(drive), error)) {
		rainbowLog("[Rainbow] Could not save file system image '" + fsname + "': " + error);
		return false;
	}
	this->fileSystemsDirty[index] = false;
	if(drive == RainbowFsTarget::EspFlash) isEspFlashFilePresent = true;
	else isSdCardFilePresent = true;
	return true;
}

void RainbowEsp::markFileSystemDirty(RainbowFsTarget drive)
{
	this->fileSystemsDirty[static_cast<uint8_t>(drive)] = true;
}

template<class I>
void RainbowEsp::sendUdpDatagramToServer(I begin, I end)
{
#if RAINBOW_DEBUG_ESP >= 1
	UDBG("[Rainbow] " + std::to_string(wall_clock_milli()) + " udp datagram to send");
#	if RAINBOW_DEBUG_ESP >= 2
	string dbgMessage = "[Rainbow] UDP data: ";
	for(I cur = begin; cur < end; ++cur) {
		dbgMessage += toHex(*cur) + " ";
	}
	UDBG(dbgMessage);
#	endif
#endif

	if(this->udp_socket != -1) {
		size_t message_size = end - begin;
		vector<uint8_t> aggregated;
		aggregated.reserve(message_size);
		aggregated.insert(aggregated.end(), begin, end);

		ssize_t n = sendto(
			this->udp_socket, cast_network_payload(aggregated.data()), static_cast<int>(aggregated.size()), 0,
			&this->server_addr, sizeof(sockaddr)
		);

		if(n == -1) {
			UDBG("[Rainbow] UDP send failed: " + string(strerror(errno)));
		} else if(static_cast<size_t>(n) != message_size) {
			UDBG("[Rainbow] UDP sent partial message");
		}
	}
}

template<class I>
void RainbowEsp::sendUdpDatagramToPool(I begin, I end)
{
#if RAINBOW_DEBUG_ESP >= 1
	UDBG("[Rainbow] " + std::to_string(wall_clock_milli()) + " udp datagram to send");
#	if RAINBOW_DEBUG_ESP >= 2
	string dbgMessage = "[Rainbow] UDP data: ";
	for(I cur = begin; cur < end; ++cur) {
		dbgMessage += toHex(*cur) + " ";
	}
	UDBG(dbgMessage);
#	endif
#endif

	if(this->udp_socket == -1) return;

	size_t message_size = end - begin;
	vector<uint8_t> aggregated;
	aggregated.reserve(message_size);
	aggregated.insert(aggregated.end(), begin, end);

	for(size_t i = 0; i < 16; i++) {
		if(this->ipAddressPool[i].ipAddress != "") {

			// Init UDP socket and store parsed address
			std::pair<bool, sockaddr> res_dest_addr = this->resolve_address(this->ipAddressPool[i].ipAddress, this->ipAddressPool[i].port);
			if(!res_dest_addr.first) {
				continue;
			}

			sockaddr dest_addr = res_dest_addr.second;

			ssize_t n = sendto(
				this->udp_socket, cast_network_payload(aggregated.data()), static_cast<int>(aggregated.size()), 0,
				&dest_addr, sizeof(sockaddr)
			);

			if(n == -1) {
				UDBG("[Rainbow] UDP send failed: " + string(strerror(errno)));
			} else if(static_cast<size_t>(n) != message_size) {
				UDBG("[Rainbow] UDP sent partial message");
			}
		}
	}
}

template<class I>
void RainbowEsp::sendTcpDataToServer(I begin, I end)
{
#if RAINBOW_DEBUG_ESP >= 1
	UDBG("[Rainbow] " + std::to_string(wall_clock_milli()) + " tcp data to send");
#	if RAINBOW_DEBUG_ESP >= 2
	string dbgMessage = "[Rainbow] TCP data: ";
	for(I cur = begin; cur < end; ++cur) {
		dbgMessage += toHex(*cur) + " ";
	}
	UDBG(dbgMessage);
#	endif
#endif

	if(this->tcp_socket != -1) {
		size_t message_size = end - begin;
		vector<uint8_t> aggregated;
		aggregated.reserve(message_size);
		aggregated.insert(aggregated.end(), begin, end);

		ssize_t n = ::send(
			this->tcp_socket,
			cast_network_payload(aggregated.data()), static_cast<int>(aggregated.size()),
#ifdef MSG_NOSIGNAL
			MSG_NOSIGNAL
#else
			0
#endif
		);
		if(n == -1) {
			int const error = GetLastSocketError();
			UDBG("[Rainbow] TCP send failed with socket error " + std::to_string(error));
			if(!IsTemporarySocketError(error)) CloseSocket(this->tcp_socket);
		} else if(static_cast<size_t>(n) != message_size) {
			UDBG("[Rainbow] TCP sent partial message");
		}
	}
}

deque<uint8_t> RainbowEsp::read_socket(int& socket, bool isPersistentConnection)
{
	if(socket == -1) return deque<uint8_t>();

	fd_set rfds;
	FD_ZERO(&rfds);
	FD_SET(socket, &rfds);

	timeval tv;
	tv.tv_sec = 0;
	tv.tv_usec = 0;

	int n_readable = ::select(socket + 1, &rfds, NULL, NULL, &tv);
	if(n_readable == -1) {
		int const error = GetLastSocketError();
		UDBG("[Rainbow] failed to check socket for data, error " + std::to_string(error));
		if(!IsTemporarySocketError(error)) CloseSocket(socket);
	} else if(n_readable > 0) {
		if(FD_ISSET(socket, &rfds)) {
			size_t const MAX_MSG_SIZE = 254;
			vector<uint8_t> data;
			data.resize(MAX_MSG_SIZE);

			sockaddr_in addr_from;
			socklen_t addr_from_len = sizeof(addr_from);
			ssize_t msg_len = ::recvfrom(
				socket, cast_network_payload(data.data()), MAX_MSG_SIZE, 0,
				reinterpret_cast<sockaddr*>(&addr_from), &addr_from_len
			);

			if(msg_len == -1) {
				int const error = GetLastSocketError();
				UDBG("[Rainbow] failed to read socket, error " + std::to_string(error));
				if(!IsTemporarySocketError(error)) CloseSocket(socket);
			} else if(msg_len == 0 && isPersistentConnection) {
				UDBG("[Rainbow] TCP connection closed by remote host");
				CloseSocket(socket);
			} else if(msg_len <= static_cast<ssize_t>(MAX_MSG_SIZE)) {
				UDBG("[Rainbow] " + std::to_string(wall_clock_milli()) + " received message of size " + std::to_string(msg_len));
#if RAINBOW_DEBUG_ESP >= 2
				string dbgMessage = "[Rainbow] socket data: ";
				for(auto it = data.begin(); it != data.begin() + msg_len; ++it) {
					dbgMessage += toHex(*it) + " ";
				}
				UDBG(dbgMessage);
#endif
				deque<uint8_t> message({
					static_cast<uint8_t>(msg_len + 1),
					static_cast<uint8_t>(fromesp_cmds_t::MESSAGE_FROM_SERVER)
				});
				message.insert(message.end(), data.begin(), data.begin() + msg_len);
				return message;
			} else {
				UDBG("[Rainbow] received a bigger message than expected");
				//TODO handle it like Rainbow's ESP handle it
			}
		}
	}
	return deque<uint8_t>();
}

void RainbowEsp::receiveDataFromServer()
{
	if(secureConnection && !secureConnection->poll(tx_messages)) {
		secureConnection.reset();
	}

	// TCP
	if(this->tcp_socket != -1) {
		deque<uint8_t> message = read_socket(this->tcp_socket, true);
		if(!message.empty()) {
			this->tx_messages.push_back(std::move(message));
		}
	}

	// UDP
	if(this->udp_socket != -1) {
		deque<uint8_t> message = read_socket(this->udp_socket, false);
		if(!message.empty()) {
			this->tx_messages.push_back(std::move(message));
		}
	}
}

void RainbowEsp::onStateRestore()
{
	// A TLS session cannot be reused across a state load.
	if(secureConnection) closeConnection();
}

void RainbowEsp::closeConnection()
{
	secureConnection.reset();

	// Close TCP socket
	CloseSocket(this->tcp_socket);

	// Close UDP socket
	CloseSocket(this->udp_socket);
}

void RainbowEsp::openConnection()
{
	this->closeConnection();

	if(this->active_protocol == server_protocol_t::TCP) {
		// Resolve server's hostname
		std::pair<bool, sockaddr> res_server_addr = this->resolve_address(this->server_settings_address, this->server_settings_port);
		if(!res_server_addr.first) {
			return;
		}
		this->server_addr = res_server_addr.second;

		// Create socket
		this->tcp_socket = socket(AF_INET, SOCK_STREAM, 0);
		if(this->tcp_socket == -1) {
			UDBG("[Rainbow] unable to create TCP socket: " + string(strerror(errno)));
		}

		// Connect to server
		int connect_res = connect(this->tcp_socket, &this->server_addr, sizeof(sockaddr));
		if(connect_res == -1) {
			UDBG("[Rainbow] unable to connect to TCP server: " + string(strerror(errno)));
			close_sock(this->tcp_socket);
			this->tcp_socket = -1;
		}
	} else if(this->active_protocol == server_protocol_t::TCP_SECURED) {
		if(!InitializeCurl()) return;
		secureConnection = std::make_unique<SecureConnection>();
		if(!secureConnection->start(server_settings_address, server_settings_port)) {
			secureConnection.reset();
		}
	} else if(this->active_protocol == server_protocol_t::UDP || this->active_protocol == server_protocol_t::UDP_POOL) {

		if(this->active_protocol == server_protocol_t::UDP) {
			// Init UDP socket and store parsed address
			std::pair<bool, sockaddr> res_server_addr = this->resolve_address(this->server_settings_address, this->server_settings_port);
			if(!res_server_addr.first) {
				return;
			}
			this->server_addr = res_server_addr.second;
		}

		this->udp_socket = socket(AF_INET, SOCK_DGRAM, 0);
		if(this->udp_socket == -1) {
			UDBG("[Rainbow] unable to connect to UDP server: " + string(strerror(errno)));
		}

		sockaddr_in bind_addr;
		bzero(reinterpret_cast<void*>(&bind_addr), sizeof(bind_addr));
		bind_addr.sin_family = AF_INET;
		bind_addr.sin_port = htons(0);
		bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
		int bind_result = bind(this->udp_socket, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(sockaddr));
		if(bind_result == -1) {
			UDBG("[Rainbow] unable to connect to UDP server: " + string(strerror(errno)));
			close_sock(this->udp_socket);
			this->udp_socket = -1;
		}
	}
}

bool RainbowEsp::getIpMacAddresses(char* macAddr, char* ipAddr)
{
#ifdef _WIN32
	WSAData d;
	if(WSAStartup(MAKEWORD(2, 2), &d) != 0) {
		return false;
	}

	DWORD dwRetVal;
	ULONG outBufLen = 0;
	PIP_ADAPTER_ADDRESSES pAddresses = NULL;

	// get buffer size needed
	dwRetVal = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, NULL, NULL, &outBufLen);
	if(dwRetVal != ERROR_BUFFER_OVERFLOW) {
		return false;
	}

	// prepare buffer
	pAddresses = (IP_ADAPTER_ADDRESSES*)malloc(outBufLen);
	if(pAddresses == NULL) {
		return false;
	}

	// get data
	dwRetVal = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, NULL, pAddresses, &outBufLen);
	if(dwRetVal != NO_ERROR) {
		free(pAddresses);
		return false;
	}

	PIP_ADAPTER_ADDRESSES selectedAddress = NULL;
	PIP_ADAPTER_UNICAST_ADDRESS selectedUnicast = NULL;
	for(PIP_ADAPTER_ADDRESSES address = pAddresses; address != NULL && selectedAddress == NULL; address = address->Next) {
		if(address->OperStatus != IfOperStatusUp || address->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
			(macAddr != NULL && address->PhysicalAddressLength < 6)) {
			continue;
		}

		for(PIP_ADAPTER_UNICAST_ADDRESS unicast = address->FirstUnicastAddress; unicast != NULL; unicast = unicast->Next) {
			if(unicast->Address.lpSockaddr == NULL || unicast->Address.lpSockaddr->sa_family != AF_INET) {
				continue;
			}
			sockaddr_in const* ipv4Address = reinterpret_cast<sockaddr_in const*>(unicast->Address.lpSockaddr);
			if((ntohl(ipv4Address->sin_addr.s_addr) >> 24) == 127) {
				continue;
			}
			selectedAddress = address;
			selectedUnicast = unicast;
			break;
		}
	}

	bool result = selectedAddress != NULL;
	if(result) {
		if(macAddr != NULL) {
			for(size_t i = 0; i < 6; i++) {
				macAddr[i] = static_cast<char>(selectedAddress->PhysicalAddress[i]);
			}
		}
		if(ipAddr != NULL) {
			memcpy(ipAddr, selectedUnicast->Address.lpSockaddr->sa_data, sizeof(selectedUnicast->Address.lpSockaddr->sa_data));
		}
	}

	// free memory
	free(pAddresses);

	return result;
#else
	return false;
#endif
}

RainbowEsp::ping_start_status_t RainbowEsp::startPing(const string& host, uint8_t count, PingMode mode)
{
	if(ping_status == ping_result_status_t::RUNNING) {
		return ping_start_status_t::BUSY;
	}

	// Resolve before accepting the request. BAD_HOST preserves the previous result.
	int badHost = 0;
	using PingPtr = std::unique_ptr<pping_s, decltype(&pping_free)>;
	PingPtr ping(pping_init(host.c_str(), &badHost), pping_free);
	if(badHost) {
		return ping_start_status_t::BAD_HOST;
	}
	ping_status = ping_result_status_t::START_FAILED;
	if(!ping) {
		return ping_start_status_t::START_FAILED;
	}

	if(count == 0) {
		count = 4;
	}
	try {
		ping_cancel = std::promise<void>();
		ping_thread = std::thread([this, ping = std::move(ping), cancel = ping_cancel.get_future(), count]() {
			using namespace std::chrono;
			PingResult result;
			uint32_t totalMs = 0;
			for(int i = 0; i < count; i++) {
				auto begin = steady_clock::now();
				if(pping_ping(ping.get()) != 0) {
					result.lost++;
				} else {
					auto ms = static_cast<uint32_t>(duration_cast<milliseconds>(steady_clock::now() - begin).count());
					totalMs += ms;
					if(result.minMs == 0 || ms < result.minMs) {
						result.minMs = ms;
					}
					result.maxMs = max(result.maxMs, ms);
				}
				if(i + 1 < count && cancel.wait_until(begin + seconds(1)) == std::future_status::ready) {
					return;
				}
			}
			if(result.lost < count) {
				result.avgMs = totalMs / (count - result.lost);
			}
			pending_ping = result;
			ping_ready = true;
		});
	} catch(const std::system_error&) {
		return ping_start_status_t::START_FAILED;
	} catch(const std::bad_alloc&) {
		return ping_start_status_t::START_FAILED;
	}
	ping_mode = mode;
	ping_status = ping_result_status_t::RUNNING;
	return ping_start_status_t::STARTED;
}

void RainbowEsp::receivePingResult()
{
	// Called on every emulated CPU cycle. Only join once the worker has finished.
	if(!ping_ready) {
		return;
	}

	// The ESP sends the low byte of each duration in units of 4 ms.
	ping_thread.join();
	ping_ready = false;
	const auto& result = pending_ping;
	ping_min = static_cast<uint8_t>(result.minMs >> 2);
	ping_max = static_cast<uint8_t>(result.maxMs >> 2);
	ping_avg = static_cast<uint8_t>(result.avgMs >> 2);
	ping_lost = result.lost;
	ping_status = ping_result_status_t::DONE;
	if(ping_mode == PingMode::Legacy) {
		tx_messages.push_back({ 5, static_cast<uint8_t>(fromesp_cmds_t::SERVER_PING), ping_min, ping_max, ping_avg, ping_lost });
	}
}

void RainbowEsp::cancelPing()
{
	if(ping_thread.joinable()) {
		ping_cancel.set_value();
		ping_thread.join();
		ping_ready = false;
	}
}

std::pair<bool, sockaddr> RainbowEsp::resolve_address(string address, uint16_t port)
{
	// Resolve IP address for hostname
	bool result = false;
	addrinfo hint;
	memset((void*)&hint, 0, sizeof(hint));
	hint.ai_family = AF_INET;
	addrinfo* addrInfo = NULL;
	sockaddr sa;
	memset(&sa, 0, sizeof(sa));

	int getresult = getaddrinfo(address.c_str(), std::to_string(port).c_str(), &hint, &addrInfo);
	if(getresult != 0) {
#ifdef _WIN32
		std::wstring gai_werror(gai_strerrorW(getresult));
		string gai_error(gai_werror.begin(), gai_werror.end());
#else
		string gai_error(gai_strerror(getresult));
#endif
		UDBG("[Rainbow] Unable to resolve server's hostname (" + address + ":" + std::to_string(port) + ") error: " + gai_error);
	} else {
		result = true;
		sa = *addrInfo->ai_addr;
	}

	freeaddrinfo(addrInfo);
	return std::make_pair(result, sa);
}

void RainbowEsp::sendDownloadResult(file_download_results_t result, int code)
{
	uint16_t value = static_cast<uint16_t>(code);
	tx_messages.push_back({
		4, static_cast<uint8_t>(fromesp_cmds_t::FILE_DOWNLOAD), static_cast<uint8_t>(result),
		static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)
	});
}

void RainbowEsp::startDownload(const string& url, RainbowFsTarget drive, const string& filename)
{
	if(download || (url.compare(0, 8, "https://") == 0 && secureConnection)) {
		sendDownloadResult(file_download_results_t::TCP_CONNECTION_ACTIVE);
		return;
	}
	if(!(wifi_config & static_cast<uint8_t>(wifi_config_flags_t::WIFI_STATION_ENABLE))) {
		sendDownloadResult(file_download_results_t::NETWORK_ERROR, static_cast<int>(file_download_network_error_t::NOT_CONNECTED));
		return;
	}

	if(!InitializeCurl()) {
		sendDownloadResult(file_download_results_t::FAILED_TO_CONNECT_TO_URL, static_cast<int>(file_download_network_error_t::DOWNLOAD_CONNECT_FAILED));
		return;
	}

	try {
		download = std::make_unique<Download>();
		download->drive = drive;
		download->filename = filename;
		download->worker = std::thread(&Download::run, download.get(), url);
	} catch(const std::exception&) {
		download.reset();
		sendDownloadResult(file_download_results_t::NETWORK_ERROR, static_cast<int>(file_download_network_error_t::NOT_ENOUGH_RAM));
	}
}

RainbowEsp::file_download_results_t RainbowEsp::writeDownload(Download& request)
{
	RainbowFsImage& fs = getFileSystem(request.drive);
	uint64_t const capacity = request.drive == RainbowFsTarget::EspFlash ? ESP_FLASH_SIZE : SD_CARD_SIZE;

	// The first notification is the end of the accepted HTTP headers.
	if(!request.opened) {
		if((request.drive == RainbowFsTarget::SdCard && !isSdCardFilePresent) || fs.HasDirectory(request.filename)) {
			return file_download_results_t::ERROR_WHILE_OPENING_DESTINATION_FILE;
		}
		for(size_t slash = request.filename.find('/', 1); slash != string::npos; slash = request.filename.find('/', slash + 1)) {
			if(fs.HasFile(request.filename.substr(0, slash))) {
				return file_download_results_t::ERROR_WHILE_OPENING_DESTINATION_FILE;
			}
		}

		RainbowFsFile* file = fs.FindFile(request.filename);
		if(file) {
			file->data.clear();
		} else {
			fs.files.push_back({ request.filename, {} });
			if(fs.GetUsedSize() > capacity) {
				fs.files.pop_back();
				return file_download_results_t::ERROR_WHILE_OPENING_DESTINATION_FILE;
			}
		}
		request.opened = true;
	} else {
		// Other commands may have modified the image since the previous chunk.
		RainbowFsFile* file = fs.FindFile(request.filename);
		if(!file || file->data.size() + request.length > 0x7fffffff || fs.GetUsedSize() + request.length > capacity) {
			return file_download_results_t::NETWORK_ERROR;
		}
		file->data.insert(file->data.end(), request.data, request.data + request.length);
	}
	markFileSystemDirty(request.drive);
	return file_download_results_t::SUCCESS;
}

void RainbowEsp::receiveDownloadResult()
{
	if(!download || !download->ready) return;

	Download& request = *download;
	if(!request.done) {
		std::lock_guard<std::mutex> lock(request.mutex);
		try {
			request.result = writeDownload(request);
		} catch(const std::bad_alloc&) {
			request.result = file_download_results_t::NETWORK_ERROR;
			request.memoryError = true;
		}
		request.ready = false;
		request.processed.notify_one();
		return;
	}

	request.worker.join();
	using NetworkError = file_download_network_error_t;
	int code = 0;
	if(request.opened && !saveFileSystem(request.drive, fsPath + (request.drive == RainbowFsTarget::EspFlash ? ".esp.fs" : ".sd.fs"))) {
		request.result = file_download_results_t::NETWORK_ERROR;
	}
	if(request.result == file_download_results_t::NETWORK_ERROR) {
		code = static_cast<int>(request.memoryError ? NetworkError::NOT_ENOUGH_RAM : NetworkError::STREAM_WRITE_ERROR);
	} else if(request.result == file_download_results_t::SUCCESS) {
		if(request.status >= 200 && !request.accepted()) {
			request.result = file_download_results_t::HTTP_STATUS_NOT_OK;
			code = static_cast<int>(request.status);
		} else if(request.error == CURLE_FAILED_INIT || request.error == CURLE_URL_MALFORMAT) {
			request.result = file_download_results_t::FAILED_TO_CONNECT_TO_URL;
			code = static_cast<int>(NetworkError::DOWNLOAD_CONNECT_FAILED);
		} else if(request.error != CURLE_OK || !request.opened) {
			request.result = file_download_results_t::NETWORK_ERROR;
			NetworkError error = NetworkError::CONNECTION_FAILED;
			switch(request.error) {
				case CURLE_OPERATION_TIMEDOUT: error = NetworkError::READ_TIMEOUT; break;
				case CURLE_WRITE_ERROR: error = NetworkError::STREAM_WRITE_ERROR; break;
				case CURLE_OUT_OF_MEMORY: error = NetworkError::NOT_ENOUGH_RAM; break;
				case CURLE_PARTIAL_FILE:
				case CURLE_RECV_ERROR: error = NetworkError::CONNECTION_LOST; break;
				case CURLE_SEND_ERROR: error = NetworkError::SEND_HEADER_FAILED; break;
				case CURLE_GOT_NOTHING: error = NetworkError::NO_HTTP_SERVER; break;
				default: break;
			}
			code = static_cast<int>(error);
		} else {
			code = static_cast<int>(request.status);
		}
	}
	sendDownloadResult(request.result, code);
	download.reset();
}

void RainbowEsp::cancelDownload()
{
	if(!download) return;
	{
		std::lock_guard<std::mutex> lock(download->mutex);
		download->cancel = true;
		download->processed.notify_one();
	}
	download->worker.join();
	download.reset();
}
