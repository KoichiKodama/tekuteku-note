// 参照する定義済マクロ
//	_WIN32 : Windows (x86,x64,arm,arm64) で定義される
//	__ANDROID__ : AndroidStudio ndk で定義される
// 指定すべきマクロ
//	MSIX : Microsoft Store アプリとしてビルドする
//	USE_SSL : https を使う

#ifdef MSIX
#define BOOST_BEAST_USE_WIN32_FILE 0
#endif

#ifdef _WIN32
	#ifndef WIN32_LEAN_AND_MEAN
	#define WIN32_LEAN_AND_MEAN
	#endif
	#define NOMINMAX
	#include <windows.h>
	#include <winrt/Windows.System.h>
	#include <winrt/Windows.Storage.h>
	#include <winrt/Windows.Foundation.h>
	#include <winrt/Windows.Foundation.Collections.h>
	#include <winrt/Windows.Networking.h>
	#include <winrt/Windows.Networking.Connectivity.h>
	#include <winrt/Windows.Networking.ServiceDiscovery.Dnssd.h>
#else
	#include <unistd.h>
	#include <sys/types.h>
	#include <ifaddrs.h>
#endif
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <mutex>
#include <vector>
#include <map>
#include <queue>
#include <algorithm>
#include <functional>
#include <chrono>
#include <filesystem>
#include <regex>

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/asio.hpp>
#include <boost/asio/spawn.hpp>
#ifdef USE_SSL
	#include <boost/beast/ssl.hpp>
	#include <boost/asio/ssl/context.hpp>
	#include <boost/beast/websocket/ssl.hpp>
#endif
#include <boost/format.hpp>
#include <boost/nowide/convert.hpp>

#if !defined(MSIX) && !defined(__ANDROID__)
	#include <boost/process/v2/popen.hpp>
	#include <boost/process/v2/environment.hpp>
	#include <boost/process/v2/start_dir.hpp>
#endif

#include "json.hpp"
#if !defined(__ANDROID__)
	#include "tray.hpp"
#endif

#ifdef _WIN32
	#pragma comment(lib,"ntdll.lib")
	#pragma comment(lib,"RuntimeObject.lib")
	#pragma comment(lib,"WindowsApp.lib")
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
static AAssetManager* aasset_mgr = nullptr;
std::string asset_read( const std::string& file_name ) {
	std::string f = "www"+file_name;
	AAsset* asset = AAssetManager_open(aasset_mgr,f.c_str(),AASSET_MODE_BUFFER);
	if (!asset) return "";
	off_t length = AAsset_getLength(asset);
	std::string content(length,'\0');
	AAsset_read(asset,&content[0],length);
	AAsset_close(asset);
	return content;
}
#else
std::string asset_read( const std::string& file_name ) {
	std::string body;
	std::ifstream f("."+file_name);
	if (f) body.append(std::istreambuf_iterator<char>(f),std::istreambuf_iterator<char>());
	return body;
}
#endif

#ifndef USE_SSL
static int DEFAULT_PORT = 80;
#else
static int DEFAULT_PORT = 443;
#endif

namespace beast = boost::beast;
namespace asio = boost::asio;

static nlohmann::json m_cfg;
static std::string m_version = "build 2026-12-21";
static std::string m_hostname_local = "";
static std::string m_logfile = "tekuteku-note.log";
static std::string m_local_folder = ".";
static std::string m_server_name = "tekuteku-note";
static std::string m_magic;
static std::mutex m_mutex_log;
static int debug_write_full = 0;
static int debug_whiteboard_update = 0;

std::string k_date_time( int days_off = 0 ) {
	std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
	tm l;
	#ifdef _WIN32
	localtime_s(&l,&t);
	if ( days_off != 0 ) {
		l.tm_mday -= days_off;
		t = mktime(&l);
		localtime_s(&l,&t);
	}
	#else
	localtime_r(&t,&l);
	if ( days_off != 0 ) {
		l.tm_mday -= days_off;
		t = mktime(&l);
		localtime_r(&t,&l);
	}
	#endif
	return ( boost::format("%04d-%02d-%02d %02d:%02d:%02d") % (l.tm_year+1900) % (l.tm_mon+1) % (l.tm_mday) % (l.tm_hour) % (l.tm_min) % (l.tm_sec) ).str();
}

void truncate_log() {
	if ( std::filesystem::exists(m_logfile) == false ) return;
	std::string fname_old = m_logfile+".old";
	if ( std::filesystem::copy_file(m_logfile,fname_old,std::filesystem::copy_options::overwrite_existing) == false ) return;
	std::ifstream ifs(fname_old);
	std::ofstream ofs(m_logfile,std::ios_base::trunc);
	if (!ifs) return;
	if (!ofs) return;
	std::string date_min = k_date_time(7);	// 7日以前のログを削除する
	std::regex r(R"(^[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2})");
	std::string s;
	while ( std::getline(ifs,s) ) {
		if ( std::regex_search(s,r) == false ) continue;
		if ( s.compare(0,date_min.length(),date_min) > 0 ) ofs << s << "\n";
	}
	ifs.close();
	ofs.close();
	std::filesystem::remove(fname_old);
}

bool log( const std::string& message, bool truncate = false ) {
	std::lock_guard<std::mutex> lock(m_mutex_log);
	std::ios_base::openmode mode = ( truncate ? std::ios_base::trunc : std::ios_base::app );
	std::ofstream out(m_logfile,mode);
	if (out) { out << k_date_time() << " " << message << "\n"; }
	#ifdef __ANDROID__
		__android_log_print(ANDROID_LOG_ERROR,"tekuteku-note","%s",message.c_str());
	#endif
	return true;
}

bool log( const boost::format& fmt, bool truncate = false ) { return log(fmt.str(),truncate); }

struct address_ipv4_t {
	address_ipv4_t() : c(0){};
	address_ipv4_t( uint32_t c, const std::string& byte_order = "net" ) : c(c) {
		if ( byte_order == "host" ) {
			union { uint32_t c; uint8_t b[4]; } x;
			x.c = c;
			b[0] = x.b[3];
			b[1] = x.b[2];
			b[2] = x.b[1];
			b[3] = x.b[0];
		}
	};
	address_ipv4_t( int a0, int a1, int a2, int a3 ) {
		b[0] = (uint8_t)a0;
		b[1] = (uint8_t)a1;
		b[2] = (uint8_t)a2;
		b[3] = (uint8_t)a3;
	};
	address_ipv4_t( const std::string& s ) {
		int i=0;
		const std::regex separator("\\.");
		for (std::sregex_token_iterator ii(s.begin(),s.end(),separator,-1),end;ii!=end;ii++) b[i++] = static_cast<uint8_t>(std::stol(*ii));
	};
	uint32_t get( int i ) const { return (uint32_t)b[i]; };
	std::string to_string() const { return ( boost::format("%u.%u.%u.%u") % get(0) % get(1) % get(2) % get(3) ).str(); };
	union {
		uint32_t c;
		uint8_t b[4];
	};
	inline bool operator==( const address_ipv4_t& r ) const { return c == r.c; };
	inline bool operator!=( const address_ipv4_t& r ) const { return !( *this == r ); }
};

struct network_t {
	address_ipv4_t address;
	address_ipv4_t mask;
	address_ipv4_t broadcast; // = (net.address.c|~(net.mask.c))
};

bool enum_network( std::vector<network_t>& result, std::string& hostname_local ) {
	result.clear();
	#ifdef _WIN32
	address_ipv4_t loopback(127,0,0,1);
	auto l = winrt::Windows::Networking::Connectivity::NetworkInformation::GetHostNames();
	for (const winrt::Windows::Networking::HostName& c : l) {
		switch (c.Type()) {
		case winrt::Windows::Networking::HostNameType::DomainName: {
			std::string s = winrt::to_string(c.CanonicalName());
			if ( s.find(".local") != std::string::npos ) hostname_local = s;
			}
			break;
		case winrt::Windows::Networking::HostNameType::Ipv4: 
			if ( c.IPInformation() ) {
				network_t net;
				net.address.c = address_ipv4_t(winrt::to_string(c.CanonicalName())).c;
				net.mask.c = (0xffffffff)>>(32-static_cast<uint8_t>(c.IPInformation().PrefixLength().Value()));
				net.broadcast.c = (net.address.c|~(net.mask.c));
				if ( net.address != loopback ) result.push_back(net);
			}
			break;
		}
	}
	#else
	struct ifaddrs *ifa,*i;
	if ( getifaddrs(&ifa) == 0 ) {
		address_ipv4_t loopback(127,0,0,1);
		for ( i=ifa;i!=NULL;i=i->ifa_next) {
			if ( i->ifa_addr == NULL ) continue;
			if ( i->ifa_addr->sa_family != AF_INET ) continue; // AF_PACKET,AF_INET, AF_INET6
			struct sockaddr_in* addr = (struct sockaddr_in*)(i->ifa_addr);
			struct sockaddr_in* mask = (struct sockaddr_in*)(i->ifa_netmask);
			if ( addr->sin_addr.s_addr == loopback.c ) continue;
			network_t net;
			net.address.c = addr->sin_addr.s_addr;
			net.mask.c = mask->sin_addr.s_addr;
			net.broadcast.c = (net.address.c|~(net.mask.c));//	GetIpAddrTable は正しい broadcast を戻さない。
			result.push_back(net);
		}
		freeifaddrs(ifa);
	}
	hostname_local = "";
	#endif
	return true;
}

using socket_t = asio::ip::tcp::socket;
#ifdef USE_SSL
	using tcp_stream_t = beast::ssl_stream<beast::tcp_stream>;
	using websocket_stream_t = beast::websocket::stream<beast::ssl_stream<beast::tcp_stream>>;
#else
	using tcp_stream_t = beast::tcp_stream;
	using websocket_stream_t = beast::websocket::stream<beast::tcp_stream>;
#endif

struct taker_info_t {
	taker_info_t() : is_readonly(false),is_init(false),whiteboard_voice_index(0) {};
	int id;	// テイカー通番
	std::string name; // テイカーのアドレスとポート
	std::string text; // 未確定テキスト
	bool is_readonly;
	bool is_init;
	int whiteboard_voice_index; // 音声認識での最初の未確定の１つ前
};
struct whiteboard_element_t {
	whiteboard_element_t() : id_voice(-1),id_speaker(0),edit(0),tobe_sent(true) {};
	whiteboard_element_t( const std::string& text, int id_voice, int id_speaker ) : text(text),id_voice(id_voice),id_speaker(id_speaker),edit(0),tobe_sent(true) {};
	std::string text;
	int id_speaker; // 話者番号
	int id_voice;	// 下位１バイトにテイカー通番を、上位バイトにテイカー毎の音声認識行番号を埋込み
	int edit;		// 編集行の排他制御のため 0:編集無 1:編集中 2:編集済 とし、編集中では編集テイカーの通番を１ビット左シフトして埋め込む
	bool tobe_sent;
};

std::map<std::shared_ptr<websocket_stream_t>,taker_info_t> m_takers;
std::vector<whiteboard_element_t> m_whiteboard;
asio::ip::port_type m_port = DEFAULT_PORT;
std::vector<network_t> m_servers;
std::priority_queue<int,std::vector<int>,std::greater<int>> id_pool;
int whiteboard_updated_index = 0;
bool whiteboard_updated = false;
bool network_changed = false;

class cancellation_manager_t {
	std::vector<std::shared_ptr<asio::cancellation_signal>> m_ll;
	std::mutex m_mutex;
public:
	void push( std::shared_ptr<asio::cancellation_signal>& p ) {
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ll.push_back(p);
	}
	void cancel() {
		std::lock_guard<std::mutex> lock(m_mutex);
		for (auto& p:m_ll) { p->emit(asio::cancellation_type::all); }
		m_ll.clear();
    }
};
cancellation_manager_t m_cancellation_mgr;

std::vector<std::string> split( const std::string& x ) {
	std::vector<std::string> l;
	std::stringstream ss(x);
	std::string e;
	while ( std::getline(ss,e,'\n') ) { if (!e.empty()) l.push_back(e); }
	return l;
}

beast::flat_buffer copy_to_buffer( const std::string& s ) {
	beast::flat_buffer b;
	size_t n = asio::buffer_copy(b.prepare(s.size()),asio::buffer(s));
	b.commit(n);
	return b;
}

bool log_whiteboard() {
	if ( m_whiteboard.empty() ) return true;
	std::ofstream out(m_logfile,std::ios_base::app);
	if (!out) return false;
	const std::string t = k_date_time()+" ";
	out << t << boost::format("==== whiteboard (%d) ====\n") % m_whiteboard.size();
	std::for_each(m_whiteboard.begin(),m_whiteboard.end(),[&out,t]( const auto& c ){
		const std::vector<std::string> l = split(c.text);
		std::for_each(l.begin(),l.end(),[&out,&t,&c]( const auto& s ){ out << t << "[" << c.id_speaker << "] " << s << "\n"; });
	});
	out << t << "==== whiteboard ====\n";
	return true;
}

class request_broadcast_event_t {
public:
	request_broadcast_event_t() : m_count(0),m_interval(200),m_stop(false) {};
	virtual ~request_broadcast_event_t() {};
	void set_interval( int msec ) { m_interval = msec; };
	void set() { m_count++; };
	void clear() { m_count = 0; m_interval = 200; m_stop = false; };
	void stop() { m_stop = true; set(); };
	bool wait( asio::yield_context yield ) {
		asio::steady_timer m_timer{yield.get_executor()};
		for (int t=0;t<10000;t+=m_interval) {
			if ( m_count != 0 ) break;
			m_timer.expires_after(asio::chrono::milliseconds(m_interval));
			boost::system::error_code ec;
			m_timer.async_wait(yield[ec]);
		}
		m_count = 0;
		return ( m_stop == true ? false : true );
	};
	bool is_stopped() const { return m_stop; };
	int count() const { return m_count; };
private:
	int m_count;
	int m_interval;
	bool m_stop;
};
asio::io_context ioc_x(6);
static std::thread thread_x{};
request_broadcast_event_t request_broadcast;

bool is_localhost( const std::string& id ) {
	const std::string localhost = "127.0.0.1";
	return id.compare(0,localhost.size(),localhost) == 0;
}

void broadcast_status( asio::yield_context yield ) {
	nlohmann::json j_whiteboard = nlohmann::json::array();
	nlohmann::json j_whiteboard_full = nlohmann::json::array();

	while (true) {
		if ( request_broadcast.wait(yield) == false ) break;

		if ( whiteboard_updated == true ) {
			j_whiteboard.clear();
			j_whiteboard_full.get_ref<std::vector<nlohmann::json>&>().resize(m_whiteboard.size());
			for (int i=whiteboard_updated_index;i<m_whiteboard.size();i++) {
				auto& c = m_whiteboard[i];
				if ( c.tobe_sent == true ) {
					nlohmann::json x;
					x["i"] = i;
					x["text"] = c.text;
					x["edit"] = (c.edit&0x01);
					x["id_speaker"] = c.id_speaker;
					j_whiteboard.emplace_back(x);
					j_whiteboard_full[i] = x;
					c.tobe_sent = false;
				}
			}
			whiteboard_updated_index = static_cast<int>(m_whiteboard.size());
			whiteboard_updated = false;
			debug_whiteboard_update++;
		}
		else j_whiteboard.clear();

		nlohmann::json j_takers;
		for (auto& e:m_takers) {
			std::shared_ptr<websocket_stream_t> p_ws = e.first;
			const taker_info_t& t = e.second;
			if ((p_ws)&&(p_ws->is_open())) {
				nlohmann::json x;
				if (!t.is_readonly) x["text"] = t.text;
				x["id"] = t.id;
				x["name"] = t.name;
				j_takers.emplace_back(x);
			}
		}

		for (auto& e:m_takers) {
			std::shared_ptr<websocket_stream_t> p_ws = e.first;
			taker_info_t& t = e.second;
			if ((p_ws)&&(p_ws->is_open())) {
				nlohmann::json x;
				x["type"] = 1;
				x["takers"] = j_takers;
				x["whiteboard_size"] = j_whiteboard_full.size();
				if ( t.is_init == true ) {
					x["whiteboard"] = j_whiteboard_full;
					t.is_init = false; debug_write_full++;
				}
				else x["whiteboard"] = j_whiteboard;
				beast::flat_buffer b = copy_to_buffer(x.dump());
				boost::system::error_code ec;
				p_ws->async_write(b.data(),yield[ec]);
				if (ec) log(boost::format("write error %s (%s)") % t.name % ec.message());
			}
			else log(boost::format("write skipped %s") % t.name);
		}

		#ifndef USE_SSL
		if ( network_changed == true ) {
			network_changed = false;
			for (auto& e:m_takers) {
				const taker_info_t& info = e.second;
				if ( is_localhost(info.name) ) {
					std::shared_ptr<websocket_stream_t> p_ws = e.first;
					nlohmann::json x;
					x["type"] = 0;
					x["id"] = info.id;
					x["name"] = info.name;
					x["server"] = nlohmann::json::array();
					for (auto ii=m_servers.begin();ii!=m_servers.end();ii++) {
						const std::string a = (*ii).address.to_string();
						x["server"].push_back(( m_port == DEFAULT_PORT ? a : ( boost::format("%s:%d") % a % m_port ).str() ));
					}
					beast::flat_buffer b = copy_to_buffer(x.dump());
					boost::system::error_code ec;
					p_ws->async_write(b.data(),yield[ec]);
					if (ec) log(boost::format("error notify network change to %s (%s)") % info.name % ec.message());
				}
			}
		}
		#endif
	}
	log("broadcast_status terminated");
}

void exec_websocket_session( std::shared_ptr<websocket_stream_t> p_ws, asio::yield_context yield ) {
	if (id_pool.empty()) { log("too many clients connected"); return; }

	taker_info_t info;
	try {
		auto p_cancel = std::make_shared<asio::cancellation_signal>();
		m_cancellation_mgr.push(p_cancel);

		boost::system::error_code ec;
		auto ep = beast::get_lowest_layer(*p_ws).socket().remote_endpoint(ec);
		info.name = ( boost::format("%s:%d") % ep.address().to_string() % ep.port() ).str();
		info.id = id_pool.top(); id_pool.pop(); // 空いている id の小さいものから配布
		info.is_init = true;

		nlohmann::json r;
		r["type"] = 0;
		r["id"] = info.id;
		r["name"] = info.name;
		r["server"] = nlohmann::json::array();
		for (auto ii=m_servers.begin();ii!=m_servers.end();ii++) {
			const std::string a = (*ii).address.to_string();
			r["server"].push_back(( m_port == DEFAULT_PORT ? a : ( boost::format("%s:%d") % a % m_port ).str() ));
		}
		if (!m_hostname_local.empty()) r["server_mdns"] = m_hostname_local+( m_port == DEFAULT_PORT ? "" : ( boost::format(":%d") % m_port ).str() );
		if ( m_local_folder != "." && is_localhost(info.name) ) r["local_folder"] = m_local_folder;
		#ifdef USE_SSL
		if ( m_cfg.contains("yyprobe") ) r["yyprobe"] = m_cfg["yyprobe"];
		if ( m_cfg.contains("vosk") ) r["vosk"] = m_cfg["vosk"];
		if ( m_cfg.contains("whisper") ) r["whisper"] = m_cfg["whisper"];
		if ( m_cfg.contains("amivoice") ) r["amivoice"] = m_cfg["amivoice"];
		if ( m_cfg.contains("google-translate") ) r["google-translate"] = m_cfg["google-translate"];
		#else
		if ( is_localhost(info.name) ) {
			if ( m_cfg.contains("yyprobe") ) r["yyprobe"] = m_cfg["yyprobe"];
			if ( m_cfg.contains("vosk") ) r["vosk"] = m_cfg["vosk"];
			if ( m_cfg.contains("whisper") ) r["whisper"] = m_cfg["whisper"];
			if ( m_cfg.contains("amivoice") ) r["amivoice"] = m_cfg["amivoice"];
			if ( m_cfg.contains("google-translate") ) r["google-translate"] = m_cfg["google-translate"];
		}
		#endif

		beast::flat_buffer b = copy_to_buffer(r.dump());
		p_ws->async_write(b.data(),yield[ec]); // m_takers 未登録なので broadcast_status とは干渉しない。
		m_takers[p_ws] = info;
		request_broadcast.set();
		log(boost::format("session start %s total=%d") % info.name % m_takers.size());

		for (;;) {
			taker_info_t& info = m_takers[p_ws];
			beast::flat_buffer buffer;
			p_ws->async_read(buffer,asio::bind_cancellation_slot(p_cancel->slot(),yield[ec]));
			if ( ec == beast::websocket::error::closed ) {
				log(boost::format("read close %s") % info.name);
				break;
			}
			// SSL 接続で ec == asio::ssl::error::stream_truncated を除外した為に無限ループになったと推測。
			if (ec) {
				log(boost::format("read %s/%s") % info.name % ec.message());
				break;
			}
			std::string s = beast::buffers_to_string(buffer.data());
			if (!s.empty()) {
				nlohmann::json json_i = nlohmann::json::parse(s);
				int status = json_i["status"];
				if ( status == 8 ) {
					log(boost::format("clear whiteboard by %s") % info.name);
					log_whiteboard();
					m_whiteboard.clear();
					std::for_each(m_takers.begin(),m_takers.end(),[]( auto& e ){ e.second.whiteboard_voice_index = 0; });
					whiteboard_updated_index = 0;
					whiteboard_updated = true;
				}
				if ( status == 9 ) info.is_init = true;
				if ( status == 2 ) {
					// 新規音声認識セッション開始
					std::for_each(m_whiteboard.begin()+info.whiteboard_voice_index,m_whiteboard.end(),[&info]( auto& c ){ if ( (c.id_voice&0xff) == info.id ) { c.id_voice = -1; if ( c.edit == 2 ) c.edit = 0; } });
					info.whiteboard_voice_index = static_cast<int>(m_whiteboard.size());
				}
				if (json_i.contains("text")) {
					std::string text = json_i["text"];
					int text_index = json_i["text_index"];
					int id_speaker = json_i["id_speaker"];
					info.is_readonly = false;
					info.text = "";
					if ( status == 1 && text.empty() == false ) {	// 空文字は無視する仕様
						if ( text_index == -1 ) {
							m_whiteboard.push_back(whiteboard_element_t(text,-1,id_speaker));
						}
						else if ( text_index >= 0 ) {
							if ( text_index < m_whiteboard.size() ) {
								auto& c = m_whiteboard[text_index];
								c.text = text;
								c.id_speaker = id_speaker;
								c.edit = ( c.id_voice == -1 ? 0:2 ); // 音声認識中の編集は c.edit = 2 で区別する
								c.tobe_sent = true;
								whiteboard_updated_index = std::min(whiteboard_updated_index,text_index);
							}
							else m_whiteboard.push_back(whiteboard_element_t(text,-1,id_speaker)); // 未確定の音声認識結果で削除されたものを編集した場合
						}
						else log(boost::format("unexpected text %s %d '%s'") % info.name % text_index % text);
						whiteboard_updated = true;
						if ( m_whiteboard.size() > std::numeric_limits<int>::max() ) throw std::runtime_error("whiteboard.size() exceeds");
					}
					else {
						info.text = text;
						if ( text_index >= 0 && text_index < m_whiteboard.size() ) {
							auto& c = m_whiteboard[text_index];
							c.text = text;
							c.edit = ((info.id<<1)|0x01);
							c.tobe_sent = true;
							whiteboard_updated_index = std::min(whiteboard_updated_index,text_index);
							whiteboard_updated = true;
						}
					}
				}
				else info.is_readonly = true;
				if ( json_i.contains("voice_text") == true && json_i["voice_text"].empty() == false ) {
					int id_speaker = json_i["id_speaker"];
					auto& l = json_i["voice_text"];
					auto ii = m_whiteboard.begin()+info.whiteboard_voice_index;
					for (int j=0;j<l.size();j++) {
						const auto& x = l[j];
						const int id = x["id"];
						const bool is_final = x["final"];
						std::string text = x["text"].get<std::string>() + ( is_final ? "" : "..." );
						ii = std::find_if(ii,m_whiteboard.end(),[id,&info]( const auto& c ){ return ( c.id_voice == (info.id|(id<<8)) ? true : false ); });
						if ( ii == m_whiteboard.end() ) {
							ii = m_whiteboard.insert(ii,whiteboard_element_t(text,(info.id|(id<<8)),id_speaker));
						}
						else {
							auto& c = (*ii);
							if ( c.edit == 0 && c.text != text ) { // 人の修正あれば音声認識結果を更新しない
								c.text = text;
								c.id_speaker = id_speaker;
								c.tobe_sent = true;
								whiteboard_updated_index = std::min(whiteboard_updated_index,static_cast<int>(std::distance(m_whiteboard.begin(),ii)));
							}
						}
						ii++;
					}
					if ( json_i.contains("voice_last") ) {
						const int id_last = json_i["voice_last"];
						for (;ii!=m_whiteboard.end();) {
							int id_voice = (*ii).id_voice;
							if ( (id_voice&0xff) == info.id && (id_voice>>8) > id_last ) { ii = m_whiteboard.erase(ii); } else { ii++; } }
					}
					if ( json_i.contains("voice_fixed") ) {
						int id_fixed = json_i["voice_fixed"];
						auto ii = m_whiteboard.begin()+info.whiteboard_voice_index;
						auto jj = std::find_if(ii,m_whiteboard.end(),[id_fixed,&info]( const auto& c ){ return ( c.id_voice == (info.id|(id_fixed<<8)) ); });
						if ( jj != m_whiteboard.end() ) info.whiteboard_voice_index = static_cast<int>(std::distance(m_whiteboard.begin(),++jj)); // voice_fixed が前と同じ場合には見つからない
					}
					whiteboard_updated = true;
				}
				request_broadcast.set();
			}
		}
		log(boost::format("session stop %s") % info.name);
	}
	catch ( boost::system::system_error& e ) { log(boost::format("boost exception in exec_websocket_session %s : %s") % info.name % e.what()); }
	catch ( std::exception& e ) { log(boost::format("exception in exec_websocket_session %s : %s") % info.name % e.what()); }

	// 編集中と音声認識中の行を確定しておく
	for (int i=0;i<m_whiteboard.size();i++) {
		auto& c = m_whiteboard[i];
		if (!((c.edit&0x01) == 1 && (c.edit>>1) == info.id )) continue;
		c.edit = 0;
		c.tobe_sent = true;
		whiteboard_updated_index = std::min<int>(whiteboard_updated_index,i);
		whiteboard_updated = true;
	}
	m_takers.erase(p_ws);
	log(boost::format("session terminated total=%d") % m_takers.size());
	request_broadcast.set();
	id_pool.push(info.id); // 切断したクライアントの id を回収
}

beast::string_view mime_type( const std::string& path_ex ) {
	if ( beast::iequals(path_ex,"html")) return "text/html";
	if ( beast::iequals(path_ex,"css" )) return "text/css";
	if ( beast::iequals(path_ex,"txt" )) return "text/plain";
	if ( beast::iequals(path_ex,"js"  )) return "application/javascript";
	if ( beast::iequals(path_ex,"json")) return "application/json";
	if ( beast::iequals(path_ex,"png" )) return "image/png";
	if ( beast::iequals(path_ex,"jpg" )) return "image/jpeg";
	if ( beast::iequals(path_ex,"gif" )) return "image/gif";
	if ( beast::iequals(path_ex,"bmp" )) return "image/bmp";
	if ( beast::iequals(path_ex,"ico" )) return "image/vnd.microsoft.icon";
	if ( beast::iequals(path_ex,"svg" )) return "image/svg+xml";
	return "application/text";
}

struct reply_t {
	tcp_stream_t& m_stream;
	asio::yield_context m_yield;

	reply_t( tcp_stream_t& stream, asio::yield_context yield ) : m_stream(stream),m_yield(yield) {};
	template<class body> void operator()( beast::http::response<body>&& msg ) const {
//		if ( msg.need_eof() ) log("unexpected need_eof() = true in reply_t");
		beast::http::response_serializer<body> s{msg};
		beast::error_code ec;
		beast::http::async_write(m_stream,s,m_yield[ec]);
		if (ec) log(boost::format("reply_t write error %s") % ec.message());
	};
};

class target_parser_t {
public:
	target_parser_t( const std::string url ) { parse(url); };
	void parse( const std::string& url ) {
		m_url = url;
		std::string::size_type i_query = url.find("?");
		std::string::size_type i_anchor = url.find("#");
		m_path = url.substr(0,i_query);
		if ( m_path.back() == '/' ) m_path += "index.html";
		std::string query = ( i_query == std::string::npos ? "" : url.substr(i_query+1,i_anchor) );
		std::string anchor = ( i_anchor == std::string::npos ? "" : url.substr(i_anchor+1) );
		m_path_ex = ( m_path.find_last_of(".") == std::string::npos ? "" : m_path.substr(m_path.find_last_of(".")+1) );

		m_params.clear();
		std::string::size_type ii = 0;
		std::string::size_type jj = query.find_first_of("&"); if ( jj == std::string::npos ) jj = query.size();
		while ( ii < query.size() ) {
			std::string a = query.substr(ii,jj-ii);
			std::string::size_type i = a.find("=");
			m_params.emplace_back(std::make_pair(a.substr(0,i),( i == std::string::npos ? "" : a.substr(i+1) )));
			ii = jj+1;
			jj = query.find_first_of("&",ii);
			if ( jj == std::string::npos ) jj = query.size();
		}
	};
	std::string path() const { return m_path; }
	std::string path_ex() const { return m_path_ex; }
	std::string url() const { return m_url; }
	std::vector<std::string> params() const {
		std::vector<std::string> r;
		std::for_each(m_params.begin(),m_params.end(),[&r]( const auto& c ){ r.emplace_back(c.first+"="+c.second); });
		return r;
	};
	std::string param( const std::string& key ) const {
		auto ii = std::find_if(m_params.begin(),m_params.end(),[key]( const auto& c ){ return c.first == key; });
		return ( ii == m_params.end() ? "" : (*ii).second );
	};

private:
	std::string m_path;
	std::string m_path_ex;
	std::vector<std::pair<std::string,std::string>> m_params;
	std::string m_url;
};

bool is_accessible( const std::string& f, bool is_local ) {
	if ( f == "/index.html" ) return true;
	if ( f == "/tekuteku.ico" ) return true;
	if ( f == "/emoji-smile.svg" ) return true;
	if ( f.substr(0,6) == "/tools" ) return true;
	if ( f == "/pi.html" ) return true;
	if ( f == "/pi-control.sh" ) return true;
	if ( f == "/ssl-keys/tekuteku-pi.crt" ) return true;
	if ( f == "/mk-config.html" ) return true;
	return false;
}

void exec_http_session( tcp_stream_t& stream, asio::yield_context yield ) {
	auto p_cancel = std::make_shared<asio::cancellation_signal>();
	m_cancellation_mgr.push(p_cancel);

	beast::error_code ec;
	asio::ip::tcp::socket& socket = beast::get_lowest_layer(stream).socket();
	asio::ip::tcp::socket::endpoint_type ep = socket.remote_endpoint(ec);
	bool is_local = ( ep.address().to_string() == "127.0.0.1" ? true:false);
	#ifdef USE_SSL
	stream.async_handshake(asio::ssl::stream_base::server,yield[ec]);
	#endif
	beast::flat_buffer buffer;
	beast::http::request<beast::http::string_body> req;

	auto response = [&req]( beast::http::status status, const std::string& msg ){
		beast::http::response<beast::http::string_body> res{status,req.version()};
		res.set(beast::http::field::content_type,"text/plain; charset=utf-8");
		res.set(beast::http::field::server,m_server_name);
		res.keep_alive(req.keep_alive());
		res.body() = msg;
		res.prepare_payload();
		return res;
	};
	auto bad_request = [&response]( const std::string& msg ){ return response(beast::http::status::bad_request,"bad_request\n"+msg); };
	auto not_found = [&response]( const std::string& msg ){ return response(beast::http::status::not_found,"not_found\n"+msg+"("+std::filesystem::current_path().string()+")"); };
	auto internal_error = [&response]( const std::string& msg ){ return response(beast::http::status::internal_server_error,"internal_server_error\n"+msg); };
	reply_t reply{stream,yield};

	beast::http::async_read(stream,buffer,req,asio::bind_cancellation_slot(p_cancel->slot(),yield[ec]));
	if ( ec == beast::http::error::end_of_stream ) {
		socket.shutdown(asio::ip::tcp::socket::shutdown_send,ec);
		return;
	}
	if (ec) return;

	target_parser_t t(req.target()); // 引数は URL の path のみ

	if ( beast::websocket::is_upgrade(req) ) {
		// magic 確認は websocket に限定
		if ( m_magic.empty() == false && t.param("magic") != m_magic ) return reply(bad_request("authentication failure"));
		auto p_ws = std::make_shared<websocket_stream_t>(std::move(stream));
		beast::websocket::stream_base::timeout opt{std::chrono::seconds(5),std::chrono::seconds(30),true};
		p_ws->set_option(opt);
		p_ws->async_accept(req,asio::bind_cancellation_slot(p_cancel->slot(),yield[ec]));
		if (ec) return;
		asio::spawn(beast::get_lowest_layer(*p_ws).socket().get_executor(),std::bind(exec_websocket_session,p_ws,std::placeholders::_1),asio::detached);
		return;
	}

	if ( req.method() != beast::http::verb::get && req.method() != beast::http::verb::head ) return reply(bad_request("unsupported http-method"));
	if ( is_accessible(t.path(),is_local) == false ) {
		log(boost::format("exec_http_session rejected '%s'") % t.path());
		return reply(not_found(t.path()));
	}

	if ( t.path_ex() == "sh" ) {
		#if defined(MSIX) || defined(__ANDROID__)
		return reply(not_found(t.path()));
		#else
		beast::http::response<beast::http::string_body> res{beast::http::status::ok,req.version()};
		res.set(beast::http::field::server,m_server_name);
		res.keep_alive(req.keep_alive());

		auto cwd = boost::process::v2::process_start_dir(std::filesystem::current_path().string());
		boost::process::v2::popen c(yield.get_executor(),"."+t.path(),t.params(),cwd);
		std::string x;
		for (;;) {
			boost::system::error_code ec;
			std::string xx;
			asio::async_read(c,asio::dynamic_buffer(xx),yield[ec]);
			x += xx;
			if (ec) {
				if ( ec == asio::error::eof ) break;
				log(boost::format("exec_http_session process %s error %s") % t.path() % ec.message());
				return reply(internal_error((boost::format("error %s") % ec.message()).str()));
			}
		}
		c.wait();
		log(boost::format("done %s") % t.url());
		x = x.substr(x.find("\n\n")+2);
		res.set(beast::http::field::content_type,"text/plain");
		res.content_length(x.size());
		res.body() = std::move(x);
		return reply(std::move(res));
		#endif
	}
	else {
		std::string body = asset_read(t.path());
		beast::http::response<beast::http::string_body> res{
			body.empty() ? beast::http::status::not_found : beast::http::status::ok, 
			req.version() 
		};
		res.set(beast::http::field::server,m_server_name);
		res.set(beast::http::field::content_type,mime_type(t.path_ex()));
		res.keep_alive(req.keep_alive());
		res.content_length(body.size());
		if ( req.method() == beast::http::verb::get ) { res.body() = body; }
		return reply(std::move(res));
	}
}

#ifdef USE_SSL
void exec_listen( asio::io_context& ioc, asio::ssl::context& ctx, asio::ip::tcp::endpoint endpoint, asio::yield_context yield ) {
	auto p_cancel = std::make_shared<asio::cancellation_signal>();
	m_cancellation_mgr.push(p_cancel);

	boost::system::error_code ec;
	asio::ip::tcp::acceptor acceptor(ioc);
	acceptor.open(endpoint.protocol());
	acceptor.set_option(asio::socket_base::reuse_address(true));
	acceptor.bind(endpoint,ec);
	if (ec) { log(boost::format("exec_listen bind error %s") % ec.message()); }
	acceptor.listen(asio::socket_base::max_listen_connections);
	for (;;) {
		socket_t socket(ioc);
		acceptor.async_accept(socket,asio::bind_cancellation_slot(p_cancel->slot(),yield[ec]));
		if (ec) {
			log(boost::format("async_accept -> %s") % ec.message());
			break;
        }
		asio::spawn(ioc,std::bind(&exec_http_session,tcp_stream_t(std::move(socket),ctx),std::placeholders::_1),asio::detached);
	}
	log("exec_listen terminated");
}
#else
void exec_listen( asio::io_context& ioc, asio::ip::tcp::endpoint endpoint, asio::yield_context yield ) {
	auto p_cancel = std::make_shared<asio::cancellation_signal>();
	m_cancellation_mgr.push(p_cancel);

	boost::system::error_code ec;
	asio::ip::tcp::acceptor acceptor(ioc);
	acceptor.open(endpoint.protocol());
	acceptor.set_option(asio::socket_base::reuse_address(true));
	acceptor.bind(endpoint,ec);
	if (ec) { log(boost::format("exec_listen bind error %s") % ec.message()); return; }
	acceptor.listen(asio::socket_base::max_listen_connections);
	for (;;) {
		socket_t socket(ioc);
		acceptor.async_accept(socket,asio::bind_cancellation_slot(p_cancel->slot(),yield[ec]));
		if (ec) {
			log(boost::format("async_accept -> %s") % ec.message());
			break;
        }
		asio::spawn(ioc,std::bind(&exec_http_session,tcp_stream_t(std::move(socket)),std::placeholders::_1),asio::detached);
	}
	log("exec_listen terminated");
}
#endif

std::string load_file_all( const std::string& fname ) {
	std::string s;
	std::ifstream x(fname);
	for (;;) {
		char b[1024];
		x.getline(b,sizeof(b));
		if (x.eof()) break;
		if (!x) {
			std::string m = (boost::format("error load_file_all %s") % fname).str();
			log(m);
			throw std::runtime_error(m);
		}
		s+=b;
		s+="\n";
	}
	return s;
}

#ifdef USE_SSL
static asio::ssl::context ctx{asio::ssl::context::tlsv12};
void load_server_certificate( asio::ssl::context& ctx, const std::string& fname_key, const std::string& fname_crt, const std::string& fname_chain, const std::string& passwd ) {
	// 証明書
	// m_server_name の値は無関係。
	// 証明書記載の common name でアクセスしないと NET::ERR_CERT_COMMON_NAME_INVALID となるので localhost で開いてはダメ。
	// nii-odca4g7rsa.cer を emulsion-labo.physics.aichi-edu.ac.jp.cer の末尾にコピーすれば動作する。

	if ( passwd != "-" ) ctx.set_password_callback([passwd](std::size_t,asio::ssl::context_base::password_purpose) { return passwd.c_str(); });
	ctx.use_private_key_file(fname_key.c_str(),asio::ssl::context::file_format::pem);
	std::string s = load_file_all(fname_crt);
	if ( fname_chain != "-" ) {
		s += "\n";
		s += load_file_all(fname_chain);
	}
	ctx.use_certificate_chain(asio::const_buffer(asio::buffer(s)));
	ctx.set_options(asio::ssl::context::default_workarounds|asio::ssl::context::no_sslv2);
}
#endif

void check_network( asio::io_context& ioc, asio::yield_context yield ) {
	auto p_cancel = std::make_shared<asio::cancellation_signal>();
	m_cancellation_mgr.push(p_cancel);
	boost::system::error_code ec;
	asio::steady_timer timer{ioc};
	while (true) {
		timer.expires_after(asio::chrono::seconds(30));
		timer.async_wait(asio::bind_cancellation_slot(p_cancel->slot(), yield[ec]));
		if (ec) break;

		std::vector<network_t> l;
		if ( enum_network(l,m_hostname_local) == false ) throw std::runtime_error("enum_network");
		if ( std::equal(l.begin(),l.end(),m_servers.begin(),m_servers.end(),[]( const network_t& a, const network_t& b ){ return a.address == b.address; }) == false ) {
			m_servers.swap(l);
			log("network changed");
			if (m_servers.empty()) log("no network");
			std::for_each(m_servers.begin(),m_servers.end(),[](const network_t& net){ log(boost::format("server : %s/%s") % net.address.to_string() % net.mask.to_string()); });
			network_changed = true;
			request_broadcast.set();
		}
	}
	log("check_network terminated");
}

void launch_browser() {
	#ifdef _WIN32
	std::string m_host_url = (boost::format("http://localhost:%d") % m_port).str();
	#ifdef MSIX
	winrt::Windows::System::Launcher::LaunchUriAsync(winrt::Windows::Foundation::Uri(winrt::to_hstring(m_host_url))).get();
	#else
	if (!( reinterpret_cast<uint64_t>(ShellExecute(NULL,"open",m_host_url.c_str(),NULL,NULL,SW_SHOWNORMAL)) > 32 )) throw std::runtime_error("spawn_client");
	#endif
	#endif
}

void terminate_server() {
	if (thread_x.joinable()) {
		request_broadcast.stop();
		m_cancellation_mgr.cancel();
		thread_x.join();
	}
	if (true) log_whiteboard();
	log(boost::format("debug_write_full = %d") % debug_write_full);
	log(boost::format("debug_whiteboard_update = %d") % debug_whiteboard_update);
	log("service stopped");
	#if defined(__ANDROID__)
	m_takers.clear();
	m_whiteboard.clear();
	m_servers.clear();
	num_connected = 0;
	whiteboard_updated_index = 0;
	whiteboard_updated = false;
	network_changed = false;
	ioc_x.restart();
	request_broadcast.clear();
	debug_write_full = 0;
	debug_whiteboard_update = 0;
	#endif
}

int main( int argc, char** argv ) {
	try {
		#ifdef _WIN32
		winrt::init_apartment();
		#ifdef MSIX
		// Microsoft Store で公開する ( msix ) 場合、起動フォルダを明示的に指定する。
		TCHAR p[MAX_PATH];
		GetModuleFileName(NULL,p,MAX_PATH);
		std::filesystem::path d = p;
		d.remove_filename();
		std::filesystem::current_path(d);
		winrt::Windows::Storage::StorageFolder local_folder = winrt::Windows::Storage::ApplicationData::Current().LocalFolder(); // LocalState フォルダの取得
		m_local_folder = std::filesystem::path(local_folder.Path().c_str()).string(); // フルパスを文字列として取得
		#else
		m_local_folder = ".";
		#endif
		#endif

		std::string fname_config = m_local_folder+"/config.json";
		while (argc) {
			argc--; argv++;
			if (argc) {
				if ( strcmp(*argv,"--config") == 0 ) { argc--; argv++; fname_config = *argv; }
				else throw std::runtime_error((boost::format("unknown option %s") % argv).str());
			}
		}
		{
		std::ifstream f(fname_config);
		if (f.is_open()) m_cfg = nlohmann::json::parse(f);
		}
		if ( m_cfg.contains("port") ) {
			m_port = m_cfg["port"].get<int>();
			m_logfile = (boost::format("%s/tekuteku-note-%04d.log") % m_local_folder % m_port).str();
		}
		else m_logfile = (boost::format("%s/tekuteku-note.log") % m_local_folder).str();
		if ( m_cfg.contains("magic") ) m_magic = m_cfg["magic"].get<std::string>();
		if ( m_cfg.contains("broadcast_interval") ) request_broadcast.set_interval(m_cfg["broadcast_interval"].get<int>());
		truncate_log();
		log(boost::format("local_folder = %s") % m_local_folder);

		#ifdef USE_SSL
		std::string key = m_cfg["ssl"][0].get<std::string>();
		std::string crt = m_cfg["ssl"][1].get<std::string>();
		std::string chain = m_cfg["ssl"][2].get<std::string>();
		std::string pwd = m_cfg["ssl"][3].get<std::string>();
		load_server_certificate(ctx,key,crt,chain,pwd);
		#endif

		// 同一ポートでの多重起動禁止
		#if !defined(__ANDROID__)
		std::string tray_name = (boost::format("tekuteku-note-%04d") % m_port).str();
		if ( tray_exist(tray_name.c_str()) == 1 ) {
			log("avoid to start multiple servers");
			launch_browser();
			return 0;
		}
		if ( tray_init(tray_name.c_str(),"tekuteku.ico") != 0 ) { log("tray_init failed"); return 0; }
		#else
		if ( thread_x.joinable() ) { log("avoid to start multiple servers."); return 0; }
		#endif

		#if defined(_WIN32) && !defined(MSIX)
		std::vector<boost::process::v2::process> m_exec;
		if ( m_cfg.contains("exec") ) { for (auto& a:m_cfg["exec"]) {
			std::string exe = "./"+a.get<std::string>()+".exe";
			m_exec.emplace_back(boost::process::v2::process(ioc_x,exe,{}));
		}}
		#endif

		for (int i=0;i<64;i++) id_pool.push(i); // クライアント id の準備
		m_whiteboard.reserve(4096);
		log(boost::format("started %s on port=%d") % m_version % m_port);
		if ( enum_network(m_servers,m_hostname_local) == false ) throw std::runtime_error("enum_network");
		if ( m_servers.empty() ) log("no network");
		std::for_each(m_servers.begin(),m_servers.end(),[](const network_t& net){ log(boost::format("server : %s/%s") % net.address.to_string() % net.mask.to_string()); });
		log(boost::format("server_mdns : %s") % m_hostname_local);

		thread_x = std::move(std::thread([]{
			try {
				#ifdef MSIX
				winrt::init_apartment();
				#endif
				auto const ep = asio::ip::tcp::endpoint{asio::ip::make_address("0.0.0.0"),m_port};
				#ifndef USE_SSL
				asio::spawn(ioc_x,std::bind(&exec_listen,std::ref(ioc_x),ep,std::placeholders::_1),asio::detached);
				#else
				asio::spawn(ioc_x,std::bind(&exec_listen,std::ref(ioc_x),std::ref(ctx),ep,std::placeholders::_1),asio::detached);
				#endif
				asio::spawn(ioc_x,std::bind(&broadcast_status,std::placeholders::_1),asio::detached);
				asio::spawn(ioc_x,std::bind(&check_network,std::ref(ioc_x),std::placeholders::_1),asio::detached);
				ioc_x.run();
				m_takers.clear();
			}
			catch ( boost::system::system_error& e ) {
				log(boost::format("boost exception in thread_x : %s") % e.what());
				#if !defined(__ANDROID__)
				tray_terminate();
				#endif
			}
			log("thread_x stopped");
		}));

		#if !defined(__ANDROID__)
			launch_browser();
			while ( tray_loop(1,terminate_server) == 0 ) {}
			#if defined(_WIN32) && !defined(MSIX)
			if ( m_cfg.contains("exec") ) { for (auto& a : m_cfg["exec"]) SendMessage(FindWindow("TRAY",a.get<std::string>().c_str()),WM_CLOSE,0,0); }
			for (auto& proc:m_exec) { proc.terminate(); }
			#endif
		#else
			if (thread_x.joinable()) thread_x.join();
			terminate_server();
		#endif
		return 0;
	}
	catch ( boost::system::system_error& e ) { log(boost::format("boost exception : %s") % e.what()); }
	catch ( std::exception& e ) { log(boost::format("exception : %s") % e.what()); }
	catch ( ... ) { log("unknown exception"); }
	#ifdef _WIN32
	MessageBoxW(NULL,L"エラーのため終了します。もう一度動かして下さい。",L"てくてくノートサーバ",MB_OK);
	#endif
	return 1;
}

#if defined(__ANDROID__)
int tekuteku_server( int port, AAssetManager* mgr, const char* internal_storage_path ) {
	if ( mgr == nullptr ) { log("aasset_mgr is null"); return 1; }
	m_port = port;
	aasset_mgr = mgr;
	if ( internal_storage_path != nullptr ) { m_local_folder = internal_storage_path; }
	return main(0,nullptr);
}
void tekuteku_stop() {
	request_broadcast.stop();
	m_cancellation_mgr.cancel();
}
#endif
