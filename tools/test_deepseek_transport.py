"""Prepare native regression checks for the production DeepSeek request flow."""
from pathlib import Path
import re
import sys

root = Path(__file__).resolve().parents[1]
out = Path(sys.argv[1] if len(sys.argv)>1 else '.codex-build-cache/deepseek-transport')
out.mkdir(parents=True, exist_ok=True)
source = (root/'main/deepseek/DeepSeekClient.cpp').read_text(encoding='utf-8')
source = re.sub(r'^#include <(?:esp_[^>]+|freertos/[^>]+)>\n', '', source, flags=re.M)
source = source.replace('#include "wifi/wifi_setting.h"', '')
config = (root/'main/deepseek/DeepSeekConfig.cpp').read_text(encoding='utf-8')
config = re.sub(r'^#include <(?:nvs|esp_log)\.h>\n', '', config, flags=re.M)
power = (root/'main/wifi/WifiRequestPowerGuard.h').read_text(encoding='utf-8')
power = re.sub(r'^#include <(?:sdkconfig\.h|esp_[^>]+)>\n', '', power, flags=re.M)
source = source.replace('#include "wifi/WifiRequestPowerGuard.h"', power)
translation = (root/'main/deepseek/ReaderTranslation.cpp').read_text(encoding='utf-8')
translation = re.sub(r'^#include <(?:nvs|esp_log)\.h>\n', '', translation, flags=re.M)
stubs = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_FAIL=-1,ESP_ERR_INVALID_ARG=0x102,ESP_ERR_TIMEOUT=1,ESP_ERR_HTTP_CONNECT=2,ESP_ERR_HTTP_WRITE_DATA=3;
constexpr int CONFIG_WIFI_SETTING_CONNECT_TIMEOUT_MS=1000;
using nvs_handle_t = int;
constexpr int NVS_READONLY=0, NVS_READWRITE=1, ESP_ERR_NVS_NOT_FOUND=4;
std::map<std::string, std::string> nvs;
int nvs_open(const char*,int,nvs_handle_t* handle){*handle=1;return ESP_OK;}
void nvs_close(nvs_handle_t){}
int nvs_error=ESP_OK;
int nvs_commit(nvs_handle_t){return ESP_OK;}
int nvs_get_str(nvs_handle_t,const char* key,char* dest,size_t* size){
    auto it=nvs.find(key);
    if(it==nvs.end())return ESP_ERR_NVS_NOT_FOUND;
    *size=it->second.size()+1;
    if(dest)memcpy(dest,it->second.c_str(),*size);
    return ESP_OK;
}
int nvs_set_str(nvs_handle_t,const char* key,const char* value){
    if(nvs_error!=ESP_OK)return nvs_error;
    nvs[key]=value;return ESP_OK;
}
int nvs_erase_key(nvs_handle_t,const char* key){return nvs.erase(key)?ESP_OK:ESP_ERR_NVS_NOT_FOUND;}
int nvs_set_u8(nvs_handle_t,const char* key,uint8_t value){nvs[key]=std::to_string(value);return ESP_OK;}
int nvs_get_u8(nvs_handle_t,const char* key,uint8_t* value){
    auto it=nvs.find(key);
    if(it==nvs.end())return ESP_ERR_NVS_NOT_FOUND;
    *value=uint8_t(std::stoi(it->second));return ESP_OK;
}
#define CONFIG_IDF_TARGET_ESP32S31 1
#define CONFIG_MBEDTLS_SSL_ALPN 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
constexpr int MALLOC_CAP_INTERNAL=1,MALLOC_CAP_SPIRAM=2;
size_t heap_caps_get_free_size(int){return 200000;}
size_t heap_caps_get_largest_free_block(int){return 64000;}
int64_t clock_us=0;
int64_t esp_timer_get_time(){return ++clock_us;}
void vTaskDelay(int ms){clock_us+=ms*1000;}
const char* esp_err_to_name(int e){return e==0?"ESP_OK":"ESP_FAIL";}
enum wifi_ps_type_t {WIFI_PS_NONE=0,WIFI_PS_MIN_MODEM=1};
wifi_ps_type_t power_save=WIFI_PS_MIN_MODEM;
struct wifi_ap_record_t {int rssi=-35;};
int esp_wifi_get_ps(wifi_ps_type_t* out){*out=power_save;return 0;}
int esp_wifi_set_ps(wifi_ps_type_t ps){power_save=ps;return 0;}
int esp_wifi_sta_get_ap_info(wifi_ap_record_t*){return 0;}
int wifi_setting_connect_saved(int){return 0;}
int wifi_setting_release(){return 0;}
bool wifi_setting_is_connected(){return true;}
void esp_crt_bundle_attach(){}
enum esp_http_client_method_t {HTTP_METHOD_GET,HTTP_METHOD_POST};
constexpr int HTTP_ADDR_TYPE_INET=1,ESP_HTTP_CLIENT_TLS_VER_TLS_1_2=12,HTTP_EVENT_ON_CONNECTED=10;
struct Client;
using esp_http_client_handle_t=Client*;
struct esp_http_client_event_t {int event_id;Client* client;void* user_data;};
struct esp_http_client_config_t {
    const char* url=nullptr;esp_http_client_method_t method=HTTP_METHOD_GET;
    int timeout_ms=0;void(*crt_bundle_attach)()=nullptr;
    const char* user_agent=nullptr;int addr_type=0,tls_version=0;
    bool disable_auto_redirect=false;
    const char** alpn_protos=nullptr;int buffer_size=0,buffer_size_tx=0;
    int(*event_handler)(esp_http_client_event_t*)=nullptr;void* user_data=nullptr;
};
enum Scenario {Normal,OneEof,TrustFailure,PersistentEof,CancelAfterEof,BodyFailure,HeaderFailure,ReadFailure,TruncatedModels,Unauthorized,AuthHeaderFailure};
Scenario scenario=Normal;
int opens=0,closes=0,writes=0;
std::atomic_bool* cancel_flag=nullptr;
std::string models=R"({"data":[{"id":"deepseek-flash"},{"id":"deepseek-v4-pro"}]})";
std::vector<std::string> posted;
std::string request_url, response_body;
std::vector<std::string> response_sequence;
esp_http_client_method_t request_method=HTTP_METHOD_GET;
std::map<std::string, std::string> headers;
struct Client {esp_http_client_config_t config;size_t offset=0;int tls=0,flags=0;std::string body;};
Client* esp_http_client_init(const esp_http_client_config_t* cfg){
    assert(cfg->addr_type==HTTP_ADDR_TYPE_INET&&cfg->tls_version==ESP_HTTP_CLIENT_TLS_VER_TLS_1_2);
    assert(cfg->crt_bundle_attach&&cfg->alpn_protos&&!strcmp(cfg->alpn_protos[0],"http/1.1"));
    assert(power_save==WIFI_PS_NONE);
    assert(cfg->disable_auto_redirect);
    assert(cfg->timeout_ms==30000);
    request_url=cfg->url;
    request_method=cfg->method;
    auto c=new Client{*cfg};
    c->body=cfg->method==HTTP_METHOD_GET?models:"data: {\"choices\":[{\"delta\":{\"content\":\"OK\"}}]}\n\ndata: [DONE]\n";
    if(scenario==Unauthorized)c->body=R"({"error":{"message":"bad API key"}})";
    if(!response_body.empty())c->body=response_body;
    if(size_t(opens)<response_sequence.size())c->body=response_sequence[opens];
    return c;
}
int esp_http_client_set_timeout_ms(Client*,int timeout){assert(timeout==2000);return ESP_OK;}
int esp_http_client_set_header(Client*,const char* key,const char* value){
    if(scenario==AuthHeaderFailure&&!strcmp(key,"Authorization"))return ESP_FAIL;
    headers[key]=value;return ESP_OK;
}
int esp_http_client_open(Client* c,int){
    ++opens;
    if(scenario==TrustFailure){c->tls=-0x2700;c->flags=1;return ESP_ERR_HTTP_CONNECT;}
    if(scenario==PersistentEof||scenario==CancelAfterEof||(scenario==OneEof&&opens==1)){
        c->tls=-0x7280;return ESP_ERR_HTTP_CONNECT;
    }
    esp_http_client_event_t event{HTTP_EVENT_ON_CONNECTED,c,c->config.user_data};
    c->config.event_handler(&event);return 0;
}
int esp_http_client_get_errno(Client*){return 0;}
int esp_http_client_get_and_clear_last_tls_error(Client* c,int* tls,int* flags){*tls=c->tls;*flags=c->flags;return c->tls?5:0;}
int esp_http_client_write(Client*,const char* bytes,int n){++writes;if(scenario==BodyFailure)return -1;posted.emplace_back(bytes,n);return n;}
int esp_http_client_fetch_headers(Client*){return scenario==HeaderFailure?-1:0;}
int esp_http_client_get_status_code(Client*){return scenario==Unauthorized?401:200;}
int esp_http_client_read(Client* c,char* out,int size){
    if(scenario==ReadFailure)return -1;
    size_t n=std::min(size_t(size),c->body.size()-c->offset);
    memcpy(out,c->body.data()+c->offset,n);c->offset+=n;return int(n);
}
bool esp_http_client_is_complete_data_received(Client* c){return scenario!=TruncatedModels&&scenario!=ReadFailure&&c->offset==c->body.size();}
int esp_http_client_close(Client*){return 0;}
int esp_http_client_cleanup(Client* c){
    ++closes;delete c;if(scenario==CancelAfterEof&&cancel_flag)*cancel_flag=true;return 0;
}
'''
tests = r'''
void reset(Scenario s){
    scenario=s;opens=closes=writes=0;posted.clear();headers.clear();response_body.clear();response_sequence.clear();
    power_save=WIFI_PS_MIN_MODEM;cancel_flag=nullptr;
}
DeepSeekClientResult chat(const std::atomic_bool* cancel=nullptr){
    DeepSeekConfig config;
    deepseek_config_load(&config);
    return DeepSeekClient::chat(config,DeepSeekModel::Flash,false,{{"user","hello",{}}},cancel);
}
int main(){
    nvs["api_key"]="old-deepseek-key";
    nvs["model"]="1";
    DeepSeekConfig config;
    assert(deepseek_config_load(&config)&&config.default_model==DeepSeekModel::Pro);
    assert(ai_provider_config(config,AiProvider::DeepSeek).api_key=="old-deepseek-key");
    reset(Normal);auto r=DeepSeekClient::validate(config);assert(r.success&&opens==1&&closes==1&&power_save==WIFI_PS_MIN_MODEM);
    models=R"({"data":[{"id":"deepseek-v4-flash"},{"id":"deepseek-v4-pro"}]})";
    reset(Normal);assert(DeepSeekClient::validate(config).success);
    models=R"({"data":[{"id":"deepseek-flash"},{"id":"deepseek-v4-pro"}]})";
    reset(OneEof);r=DeepSeekClient::validate(config);assert(r.success&&r.error.empty()&&opens==2&&closes==2);
    reset(TrustFailure);r=chat();assert(!r.success&&opens==1&&writes==0&&closes==1);
    reset(PersistentEof);r=chat();assert(!r.success&&opens==2&&writes==0&&closes==2);
    reset(OneEof);r=chat();assert(r.success&&r.content=="OK"&&r.error.empty()&&opens==2&&writes==1&&closes==2);
    assert(posted[0].find("\"model\":\"deepseek-flash\"")!=std::string::npos);
    reset(BodyFailure);r=chat();assert(!r.success&&opens==1&&writes==1&&closes==1);
    reset(HeaderFailure);r=chat();assert(!r.success&&opens==1&&writes==1&&closes==1);
    reset(ReadFailure);r=chat();assert(!r.success&&opens==1&&writes==1&&closes==1);
    reset(TruncatedModels);r=DeepSeekClient::validate(config);assert(!r.success&&r.error=="DeepSeek response was interrupted");
    reset(Unauthorized);r=DeepSeekClient::validate(config);assert(!r.success&&r.http_status==401&&r.error=="bad API key"&&opens==1);
    std::atomic_bool cancel{false};reset(CancelAfterEof);cancel_flag=&cancel;r=chat(&cancel);
    assert(r.canceled&&!r.success&&opens==1&&writes==0&&closes==1);
    assert(power_save==WIFI_PS_MIN_MODEM);
    cancel=true;reset(Normal);r=chat(&cancel);assert(r.canceled&&opens==0);
    assert(ai_save_api_key(AiProvider::Tencent," \t\"Bearer test-tencent\"\r\n")==ESP_OK);
    assert(ai_save_api_key(AiProvider::Alibaba,"test-alibaba")==ESP_OK);
    assert(ai_save_api_key(AiProvider::Tencent,"broken\r\nInjected")==ESP_ERR_INVALID_ARG);
    assert(ai_save_api_key(AiProvider::Tencent,"   ")==ESP_ERR_INVALID_ARG);
    assert(ai_save_api_key(AiProvider::Tencent,"test-***-key")==ESP_ERR_INVALID_ARG);
    assert(ai_save_api_key(AiProvider::Tencent,std::string(256,'x'))==ESP_ERR_INVALID_ARG);
    nvs_error=ESP_FAIL;
    assert(ai_save_api_key(AiProvider::Tencent,"replacement")==ESP_FAIL);
    nvs_error=ESP_OK;
    assert(nvs.at("tx_key")=="test-tencent");
    assert(!ai_save_alibaba_url("http://example.org/v1"));
    assert(!ai_save_alibaba_url("https://example.org@other.example/v1"));
    assert(ai_save_alibaba_url("https://workspace.example/compatible-mode/v1/"));
    AiModelConfig extra;
    extra.id="vision-model";
    extra.input=AiText|AiImage|AiVideo;
    extra.output=AiText|AiAudio;
    assert(ai_save_model(AiProvider::Tencent,extra,true));
    assert(!ai_save_model(AiProvider::Tencent,extra,true));
    assert(deepseek_config_load(&config));
    assert(config.models.size()==5);
    auto tencent=config.models[2];
    auto vision=config.models[3];
    const auto alibaba=config.models[4];
    assert(vision.id=="vision-model"&&vision.multimodal()&&vision.output==(AiText|AiAudio));
    AiModelConfig only_audio;
    only_audio.input = only_audio.output = AiAudio;
    assert(!only_audio.multimodal()&&!ai_text_chat_available(config,only_audio));
    assert(ai_model_from_storage_id(ai_model_storage_id(vision.ref))==vision.ref);
    assert(ai_save_api_key(AiProvider::DeepSeek,"")==ESP_OK);
    assert(deepseek_config_load(&config)&&config.default_model==tencent.ref);
    const std::vector<DeepSeekMessage> turns={{"user","one",{}},{"assistant","two",{}},{"user","three",{}}};

    reset(Normal);
    r=DeepSeekClient::validate(config,AiProvider::Tencent);
    assert(r.success&&r.http_status==200&&r.content=="TokenHub Guangzhou API Key verified");
    assert(request_method==HTTP_METHOD_GET&&writes==0&&opens==1&&closes==1);
    assert(request_url=="https://tokenhub.tencentmaas.com/v1/models");
    assert(headers.at("Authorization")=="Bearer test-tencent");

    reset(Unauthorized);
    response_body=R"({"error":{"code":"401002"}})";
    r=DeepSeekClient::validate(config,AiProvider::Tencent);
    assert(!r.success&&r.http_status==401&&r.error=="TokenHub API Key is invalid or for another region (401002)");
    assert(request_method==HTTP_METHOD_GET&&writes==0&&opens==1&&closes==1);

    reset(Normal);
    response_body=R"({"choices":[{"message":{"content":"hey","reasoning_content":"hidden"}}]})";
    r=DeepSeekClient::chat(config,tencent.ref,false,turns);
    assert(r.success&&r.content=="hey");
    assert(request_url=="https://tokenhub.tencentmaas.com/v1/chat/completions");
    assert(headers.at("Authorization")=="Bearer test-tencent"&&!headers.count("x-api-key"));
    assert(posted.at(0).find("\"stream\":false")!=std::string::npos);

    reset(AuthHeaderFailure);
    r=DeepSeekClient::chat(config,tencent.ref,false,turns);
    assert(!r.success&&r.http_status==0&&opens==0&&writes==0&&closes==1);

    reset(Unauthorized);
    response_body=R"({"error":{"code":"401002","message":"Do not display test-tencent","request_id":"7e6dc7d0-a8d7-4993-a74d-f6cd24b33925"}})";
    r=DeepSeekClient::chat(config,tencent.ref,false,turns);
    assert(!r.success&&r.http_status==401&&r.error=="TokenHub API Key is invalid or for another region (401002)");
    assert(opens==1&&writes==1&&closes==1);

    reset(Unauthorized);
    response_body=R"({"error":{"code":"401003"}})";
    r=DeepSeekClient::chat(config,tencent.ref,false,turns);
    assert(!r.success&&r.error=="TokenHub API Key has expired (401003)");

    reset(Unauthorized);
    response_body=R"({"error":{"code":"401004"}})";
    r=DeepSeekClient::chat(config,tencent.ref,false,turns);
    assert(!r.success&&r.error=="TokenHub API Key is disabled (401004)");

    reset(Normal);
    tencent.protocol=AiProtocol::Responses;
    assert(ai_save_model(AiProvider::Tencent,tencent,false));
    deepseek_config_load(&config);
    response_body=R"({"output":[{"type":"reasoning","content":[]},{"type":"message","content":[{"type":"output_text","text":"one"},{"type":"output_text","text":" two"}]}]})";
    r=DeepSeekClient::chat(config,tencent.ref,false,turns);
    assert(r.success&&r.content=="one two");
    assert(request_url=="https://tokenhub.tencentmaas.com/v1/responses");
    assert(posted.at(0).find("\"input\":[")!=std::string::npos);
    assert(posted.at(0).find("\"role\":\"assistant\"")!=std::string::npos);

    reset(Normal);
    tencent.protocol=AiProtocol::Messages;
    assert(ai_save_model(AiProvider::Tencent,tencent,false));
    deepseek_config_load(&config);
    response_body=R"({"content":[{"type":"thinking","thinking":"hidden"},{"type":"text","text":"reply"}]})";
    r=DeepSeekClient::chat(config,tencent.ref,false,turns);
    assert(r.success&&r.content=="reply");
    assert(request_url=="https://tokenhub.tencentmaas.com/v1/messages");
    assert(headers.at("x-api-key")=="test-tencent"&&headers.at("anthropic-version")=="2023-06-01");
    assert(!headers.count("Authorization")&&posted.at(0).find("\"max_tokens\":")!=std::string::npos);

    reset(Unauthorized);
    response_body=R"({"type":"error","error":{"type":"authentication_error","message":"Do not display test-tencent","reqid":"e556c76e-acf8-46ef-88f4-8395f3cd6ffc"}})";
    r=DeepSeekClient::chat(config,tencent.ref,false,turns);
    assert(!r.success&&r.http_status==401&&r.error=="TokenHub authentication rejected (HTTP 401)");
    assert(headers.at("x-api-key")=="test-tencent"&&opens==1&&writes==1);

    reset(Normal);
    response_body=R"({"choices":[{"message":{"content":"world"}}]})";
    r=DeepSeekClient::chat(config,alibaba.ref,false,turns);
    assert(r.success&&r.content=="world");
    assert(request_url=="https://workspace.example/compatible-mode/v1/chat/completions");
    assert(headers.at("Authorization")=="Bearer test-alibaba");

    reset(ReadFailure);
    r=DeepSeekClient::chat(config,alibaba.ref,false,turns);
    assert(!r.success&&r.error=="Model response was interrupted"&&writes==1);

    const std::string instruction = "Translate into Japanese.";
    const std::vector<DeepSeekMessage> passage = {{"user", "A reading passage", {}}};
    reset(Normal);
    nvs["api_key"] = "test-deepseek-key";
    deepseek_config_load(&config);
    response_body = "data: {\"choices\":[{\"delta\":{\"content\":\"partial\"}}]}\n\n"
                    "data: {\"choices\":[{\"finish_reason\":\"length\"}]}\n\ndata: [DONE]\n";
    r = DeepSeekClient::chat(config, DeepSeekModel::Flash, false, passage, nullptr, nullptr, nullptr, instruction);
    assert(r.success && r.truncated);
    assert(posted.at(0).find("\"role\":\"system\",\"content\":\"Translate into Japanese.\"") != std::string::npos);
    assert(posted.at(0).find("\"role\":\"user\",\"content\":\"A reading passage\"") != std::string::npos);

    reset(Normal);
    response_body = R"({"choices":[{"message":{"content":"partial"},"finish_reason":"length"}]})";
    r = DeepSeekClient::chat(config, alibaba.ref, false, passage, nullptr, nullptr, nullptr, instruction);
    assert(r.success && r.truncated);
    assert(posted.at(0).find("\"role\":\"system\",\"content\":\"Translate into Japanese.\"") != std::string::npos);

    reset(Normal);
    response_body = R"({"content":[{"type":"text","text":"partial"}],"stop_reason":"max_tokens"})";
    r = DeepSeekClient::chat(config, tencent.ref, false, passage, nullptr, nullptr, nullptr, instruction);
    assert(r.success && r.truncated);
    assert(posted.at(0).find("\"system\":\"Translate into Japanese.\"") != std::string::npos);

    reset(Normal);
    tencent.protocol = AiProtocol::Responses;
    assert(ai_save_model(AiProvider::Tencent, tencent, false));
    deepseek_config_load(&config);
    response_body = R"({"status":"incomplete","output":[{"type":"message","content":[{"type":"output_text","text":"partial"}]}]})";
    r = DeepSeekClient::chat(config, tencent.ref, false, passage, nullptr, nullptr, nullptr, instruction);
    assert(r.success && r.truncated);
    assert(posted.at(0).find("\"instructions\":\"Translate into Japanese.\"") != std::string::npos);

    std::atomic_bool translate_cancel{false};
    using reader_translation::Language;
    const std::string cut = R"({"choices":[{"message":{"content":"partial"},"finish_reason":"length"}]})";
    const std::string empty = R"({"choices":[{"message":{"content":null,"reasoning_content":"only thoughts"},"finish_reason":"stop"}]})";
    const std::string full = R"({"choices":[{"message":{"content":"  Complete. \n"},"finish_reason":"stop"}]})";

    reset(Normal);
    response_sequence = {cut, full};
    r = reader_translation::translate_chunk(config, alibaba.ref, Language::English, "Some text.", translate_cancel);
    assert(r.success && !r.truncated && r.content == "Complete." && writes == 2);
    assert(posted.at(0).find("\"max_tokens\":2048") != std::string::npos);
    assert(posted.at(1).find("\"max_tokens\":4096") != std::string::npos);
    assert(posted.at(0).find("\"enable_thinking\":false") != std::string::npos);

    reset(Normal);
    response_sequence = {empty, full};
    r = reader_translation::translate_chunk(config, alibaba.ref, Language::English, "Some text.", translate_cancel);
    assert(r.success && r.content == "Complete." && writes == 2);

    reset(Normal);
    response_body = empty;
    r = reader_translation::translate_chunk(config, alibaba.ref, Language::English, "Missing reply.", translate_cancel);
    assert(!r.success && r.empty_text && r.error == "Model returned no text" && writes == 2);

    reset(Normal);
    response_sequence = {cut, cut,
        R"({"choices":[{"message":{"content":[{"type":"text","text":"One"}]},"finish_reason":"stop"}]})",
        R"({"choices":[{"message":{"content":"Two"},"finish_reason":"stop"}]})"};
    r = reader_translation::translate_chunk(config, alibaba.ref, Language::English,
                                            "First paragraph.\nSecond paragraph.", translate_cancel);
    assert(r.success && r.content == "One\n\nTwo" && writes == 4);
    assert(posted.at(2).find("\"content\":\"First paragraph.\\n\"") != std::string::npos);
    assert(posted.at(3).find("\"content\":\"Second paragraph.\"") != std::string::npos);

    reset(Normal);
    response_body = cut;
    r = reader_translation::translate_chunk(config, alibaba.ref, Language::English, "x", translate_cancel);
    assert(r.truncated && writes == 2);

    reset(Normal);
    response_body = R"({"status":"completed","output_text":"Translation"})";
    r = reader_translation::translate_chunk(config, tencent.ref, Language::English, "Some text.", translate_cancel);
    assert(r.success && r.content == "Translation" && writes == 1);

    reset(Normal);
    response_body = R"({"status":"incomplete","incomplete_details":{"reason":"content_filter"},"output_text":"partial"})";
    r = reader_translation::translate_chunk(config, tencent.ref, Language::English, "Some text.", translate_cancel);
    assert(!r.success && !r.truncated && !r.empty_text && writes == 1);

    reset(Normal);
    tencent.protocol = AiProtocol::Chat;
    assert(ai_save_model(AiProvider::Tencent, tencent, false));
    deepseek_config_load(&config);
    response_body = full;
    r = reader_translation::translate_chunk(config, tencent.ref, Language::English, "Some text.", translate_cancel);
    assert(r.success && posted.at(0).find("\"thinking\":{\"type\":\"disabled\"}") != std::string::npos);

    std::string source_text;
    for (int i=0; i < 1200; ++i) source_text += "\xe4\xb8\xad";
    const auto chunks = reader_translation::split_text(source_text);
    assert(chunks.size() > 1);
    std::string joined;
    for (const auto part : chunks) {
        assert(part.size() <= 1400 && part.size() % 3 == 0);
        joined += part;
    }
    assert(joined == source_text);
    assert(reader_translation::split_text(" \n\t").empty());
    assert(reader_translation::save_model(tencent));
    assert(reader_translation::save_language(reader_translation::Language::Japanese));
    using reader_translation::DisplayMode;
    assert(reader_translation::load_preferences().display_mode == DisplayMode::Translation);
    assert(reader_translation::save_display_mode(DisplayMode::TopBottom));
    assert(!reader_translation::save_display_mode(DisplayMode::Count));
    auto prefs = reader_translation::load_preferences();
    assert(prefs.display_mode == DisplayMode::TopBottom);
    assert(prefs.language == reader_translation::Language::Japanese);
    assert(reader_translation::selected_model(prefs, config)->id == "hy4-flash");
    prefs.model_id = "wrong-id";
    assert(!reader_translation::selected_model(prefs, config));

    puts("AI transport and reading translation PASS: legacy streaming, cloud protocols, model properties, isolated keys, pre-body reconnect and Wi-Fi restoration");
}
'''
(out/'esp_err.h').write_text('#pragma once\n', encoding='utf-8')
(out/'test.cpp').write_text(stubs+'\n'+source+'\n#define TAG AI_CONFIG_TAG\n'+config+'\n#undef TAG\n'+translation+'\n'+tests, encoding='utf-8')
print(f'Native DeepSeek transport check ready: {out / "test.cpp"}')
