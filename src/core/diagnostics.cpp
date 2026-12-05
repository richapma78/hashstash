#include "core/diagnostics.h"
#include <algorithm>
#include <deque>
#include <exception>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <regex>
#include <sstream>
#include "core/hash.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <cctype>
#include <ctime>
#include <cctype>
#include <ctime>
namespace hs {
using json = nlohmann::json;
namespace {
thread_local OperationLog* active_operation = nullptr;
std::mutex log_mutex;
long process_id() {
#ifdef _WIN32
  return static_cast<long>(GetCurrentProcessId());
#else
  return static_cast<long>(getpid());
#endif
}
std::string clean_log_text(std::string text) {
  static const std::regex bearer(R"((Bearer\s+)[^\s",]+)",std::regex::icase);
  static const std::regex secret(R"(((?:token|password|secret|api[_-]?key|authorization)\s*[=:]\s*)[^\s&",]+)",std::regex::icase);
  static const std::regex userinfo(R"((https?://)[^/@\s]+:[^/@\s]+@)",std::regex::icase);
  text=std::regex_replace(text,bearer,"$1<redacted>");
  text=std::regex_replace(text,secret,"$1<redacted>");
  text=std::regex_replace(text,userinfo,"$1<redacted>@");
  if(text.size()>1200)text.resize(1200);
  return text;
}
json clean_log_fields(json value) {
  if(value.is_object()) {
    for(auto& [key,item]:value.items()) {
      std::string k=key;
      std::transform(k.begin(),k.end(),k.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
      if(k=="code"||k=="content"||k=="body"||k=="arguments"||k=="params"||k=="headers"||k=="environment"||
         k.find("token")!=std::string::npos||k.find("password")!=std::string::npos||k.find("secret")!=std::string::npos||k=="key"||k=="api_key"||k=="apikey"||k=="api-key"||k=="authorization"||k=="reason")
        item="<redacted>";
      else item=clean_log_fields(item);
    }
  } else if(value.is_array()) {
    for(auto& item:value)item=clean_log_fields(item);
  } else if(value.is_string()) value=clean_log_text(value.get<std::string>());
  return value;
}
std::string log_time() {
  auto now=std::chrono::system_clock::now();
  auto epoch=std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  std::time_t seconds=std::chrono::system_clock::to_time_t(now);
  std::tm utc=*std::gmtime(&seconds);
  std::ostringstream out;
  out<<std::put_time(&utc,"%Y-%m-%dT%H:%M:%S")<<'.'<<std::setw(3)<<std::setfill('0')<<(epoch%1000)<<'Z';
  return out.str();
}
}

void log_event(const fs::path& directory, const std::string& event, const json& fields) noexcept {
  try {
    fs::path dir=directory.empty()&&active_operation?active_operation->directory():directory;
    if(dir.empty())return;
    std::lock_guard<std::mutex> guard(log_mutex);
    fs::create_directories(dir);
    fs::path file=dir/("events-"+std::to_string(process_id())+".jsonl");
    std::error_code ec;
    if(fs::exists(file,ec)&&fs::file_size(file,ec)>2*1024*1024) {
      for(int n=3;n>=1;--n) {
        fs::path target=from_utf8(to_generic(file)+"."+std::to_string(n));
        fs::path from=n==1?file:from_utf8(to_generic(file)+"."+std::to_string(n-1));
        fs::remove(target,ec);ec.clear();
        if(fs::exists(from,ec))fs::rename(from,target,ec);
      }
    }
    json entry=clean_log_fields(fields);
    if(!entry.is_object())entry=json::object();
    entry["time"]=log_time();entry["event"]=event;entry["pid"]=process_id();
    if(active_operation) {
      entry["trace_id"]=active_operation->trace();
      entry["span_id"]=active_operation->span();
    }
    std::ofstream out(file,std::ios::binary|std::ios::app);
    out<<entry.dump()<<'\n';
  } catch(...) {}
}

OperationLog::OperationLog(fs::path directory, std::string event, json fields, std::string trace) noexcept {
  try {
    previous_=active_operation;
    directory_=directory.empty()&&previous_?previous_->directory():std::move(directory);
    if(directory_.empty())return;
    event_=std::move(event);fields_=std::move(fields);
    bool valid=!trace.empty()&&trace.size()<=64&&
      trace.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")==std::string::npos;
    trace_=valid?trace:previous_?previous_->trace():new_uuid();
    span_=new_uuid();
    if(previous_)fields_["parent_span_id"]=previous_->span();
    start_=std::chrono::steady_clock::now();exceptions_=std::uncaught_exceptions();
    enabled_=true;active_operation=this;
    log_event(directory_,event_+".start",fields_);
  } catch(...) {enabled_=false;active_operation=previous_;}
}

OperationLog::~OperationLog() noexcept {
  if(!enabled_)return;
  try {
    fields_["duration_ms"]=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start_).count();
    fields_["outcome"]=failed_||std::uncaught_exceptions()>exceptions_?"error":"ok";
    log_event(directory_,event_+".end",fields_);
  } catch(...) {}
  active_operation=previous_;
}
void OperationLog::error(const std::string& message) noexcept {
  failed_=true;
  try {fields_["error"]=clean_log_text(message);}catch(...) {}
}
void OperationLog::annotate(const json& fields) noexcept {
  try {fields_.update(fields);}catch(...) {}
}
std::string current_trace_id() {return active_operation?active_operation->trace():"";}

json recent_logs(const fs::path& directory, int limit) {
  limit=std::clamp(limit,1,500);
  std::vector<fs::path> files;
  std::error_code ec;
  if(!fs::exists(directory,ec))return json::array();
  for(auto& entry:fs::directory_iterator(directory)) {
    std::string name=to_generic(entry.path().filename());
    if(entry.is_regular_file()&&starts_with(name,"events-")&&name.find(".jsonl")!=std::string::npos)
      files.push_back(entry.path());
  }
  std::sort(files.begin(),files.end(),[](const fs::path& a,const fs::path& b){return fs::last_write_time(a)>fs::last_write_time(b);});
  if(files.size()>20)files.resize(20);
  std::vector<json> entries;
  for(auto& file:files) {
    std::ifstream in(file,std::ios::binary);
    std::deque<json> tail;
    for(std::string line;std::getline(in,line);) {
      try {tail.push_back(json::parse(line));if(static_cast<int>(tail.size())>limit)tail.pop_front();}catch(...) {}
    }
    entries.insert(entries.end(),tail.begin(),tail.end());
  }
  std::sort(entries.begin(),entries.end(),[](const json& a,const json& b){return a.value("time","")<b.value("time","");});
  if(static_cast<int>(entries.size())>limit)entries.erase(entries.begin(),entries.end()-limit);
  return entries;
}
}
