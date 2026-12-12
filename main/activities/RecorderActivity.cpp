#include "activities/ActivityManager.h"
#include "activities/StatusBarActivity.h"
#include "audio/S31CallAudio.h"
#include "audio/S31Recorder.h"
#include "audio/audio_radio.h"
#include "boards/MyPaperS31/StandbyS31.h"
#include "deepseek/DeepSeekClient.h"
#include "ui/TextInputOverlay.h"
#include "ui/UiLocale.h"
#include "ui/home_icons_1bpp.h"
#include "ui/icon_bitmap_1bpp.h"

#include <array>
#include <ctime>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <memory>
#include <sys/stat.h>
#include <vector>

namespace {
using ui_locale::TextId;
using ui_locale::text;
using Recording = s31_call_audio::Recording;
constexpr int margin = 34, nav_y = 120, list_top = 172, row_height = 116, day_height = 51;
constexpr int player_height = 300;
constexpr int wave_y = 545, wave_height = 200;
constexpr uint32_t transcription_seconds = 30;

struct Clip {
    std::string path, name, date, hour;
    time_t stamp;
    uint32_t length;
    bool call, transcript;
};

std::string transcript_path(const std::string &path)
{
    return path.substr(0,path.size()-4) + ".txt";
}

std::string format_time(uint32_t ms)
{
    const unsigned seconds = ms / 1000;
    char value[24];
    if (seconds >= 3600)
        snprintf(value,sizeof(value),"%u:%02u:%02u",seconds/3600,seconds/60%60,seconds%60);
    else
        snprintf(value,sizeof(value),"%02u:%02u",seconds/60,seconds%60);
    return value;
}

struct TranscriptJob {
    std::string source;
    std::atomic_bool canceled{false}, done{false};
    std::atomic<unsigned> progress{0};
    TextId result = TextId::AiSpeechServiceFailed;
};

TextId transcribe(TranscriptJob &job)
{
    DeepSeekConfig config;
    deepseek_config_load(&config);
    if (!ai_selected_speech_model(config)) return TextId::AiSpeechConfigure;
    if (ai_provider_config(config,AiProvider::Alibaba).api_key.empty()) return TextId::AiSpeechAlibabaKey;
    std::unique_ptr<FILE, decltype(&fclose)> source(fopen(job.source.c_str(),"rb"),fclose);
    s31_recorder::Wav wav;
    if (!source || !wav.read(source.get())) return TextId::RecorderError;
    const size_t chunk = std::min(wav.bytes / 2, wav.rate * transcription_seconds);
    std::unique_ptr<int16_t, decltype(&free)> pcm(
        static_cast<int16_t *>(heap_caps_malloc(chunk * sizeof(int16_t),MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),free);
    if (!pcm) return TextId::RecorderError;
    const auto target = transcript_path(job.source);
    const auto staged = target + "." + std::to_string(esp_random()) + ".part";
    FILE *output = fopen(staged.c_str(),"wb");
    if (!output) return TextId::RecorderError;
    TextId status = TextId::RecorderSaved;
    bool any_text = false;
    for (uint32_t offset = 0; offset < wav.bytes/2 && !job.canceled.load();) {
        const size_t count = std::min<size_t>(chunk,wav.bytes/2-offset);
        if (fread(pcm.get(),sizeof(int16_t),count,source.get()) != count) {
            status = TextId::RecorderError;
            break;
        }
        auto result = DeepSeekClient::transcribe(config,pcm.get(),count,wav.rate,&job.canceled);
        if ((!result.success && !result.empty_text) || result.truncated) {
            status = TextId::AiSpeechServiceFailed;
            break;
        }
        if (result.success && !result.content.empty()) {
            if ((any_text && fputs("\n\n",output) == EOF) ||
                fwrite(result.content.data(),1,result.content.size(),output) != result.content.size()) {
                status = TextId::RecorderError;
                break;
            }
            any_text = true;
        }
        offset += count;
        job.progress.store(uint64_t(offset) * 200 / wav.bytes);
    }
    if (fclose(output) != 0) status = TextId::RecorderError;
    if (job.canceled.load()) status = TextId::Canceled;
    if (status == TextId::RecorderSaved && !any_text) status = TextId::AiSpeechNoText;
    if (status == TextId::RecorderSaved && rename(staged.c_str(),target.c_str()) != 0)
        status = TextId::RecorderError;
    if (status != TextId::RecorderSaved) remove(staged.c_str());
    return status;
}

void transcript_task(void *arg)
{
    {
        std::unique_ptr<std::shared_ptr<TranscriptJob>> holder(
            static_cast<std::shared_ptr<TranscriptJob> *>(arg));
        auto &job = **holder;
        job.result = transcribe(job);
        job.done.store(true);
    }
    vTaskDelete(nullptr);
}

class RecorderActivity final : public StatusBarActivity {
    enum class Page { List, Capture, Detail };
    Page page = Page::List;
    std::vector<Clip> clips;
    std::vector<std::string> lines;
    Clip selected{};
    size_t first = 0;
    std::unique_ptr<FILE, decltype(&fclose)> transcript{nullptr,fclose};
    std::vector<long> transcript_pages;
    size_t transcript_page = 0;
    long transcript_end = 0, transcript_pos = 0;
    bool transcript_loading = false;
    int transcript_line_width = 0;
    std::string transcript_line;
    size_t word_break = 0;
    long word_next = 0;
    std::shared_ptr<TranscriptJob> job;
    ui::TextInputOverlay keyboard;
    TextId notice = TextId::Count;
    bool dirty = true, capturing = false, paused = false, playing = false;
    bool dragging = false, seek_pending = false, presented = false;
    uint32_t position = 0, painted_position = UINT32_MAX, contact_sequence = 0;
    int painted_x = -1;
    uint32_t last_tick = 0, last_activity = 0;
    unsigned action = 0, painted_progress = 101;
    Recording previous = Recording::Idle;
    std::array<unsigned,48> waveform{};

    int width() const { return M5.Display.width(); }
    int height() const { return M5.Display.height(); }
    int player_top() const { return height()-player_height; }
    int clip_y(size_t index, size_t start) const
    {
        int y=list_top;
        for (size_t i=start; i<=index; ++i) {
            if (i==start || clips[i].date!=clips[i-1].date) y+=day_height;
            if (i<index) y+=row_height;
        }
        return y;
    }

    size_t next_page(size_t start) const
    {
        size_t i=start;
        while(i<clips.size() && clip_y(i,start)+row_height<=height()-165) ++i;
        return i;
    }
    int body_font() const { return system_font::pixel_size(); }
    int line_height() const { return system_font::line_height(body_font()) + 7; }
    size_t page_lines() const { return std::max(1,(player_top()-342)/line_height()); }

    void center(const std::string &s, int x, int y, int size, int max_width,
                uint16_t fg=TFT_BLACK, uint16_t bg=TFT_WHITE)
    {
        const auto label = app_status_bar::fit(s,max_width,size);
        system_font::draw_on_background(M5.Display,label,x-system_font::measure(label,size)/2,
            system_font::centered_y(label,y,size),size,fg,bg);
    }

    void pill(TextId id, int x, int y, int w)
    {
        M5.Display.fillRoundRect(x-w/2,y-43,w,86,43,TFT_BLACK);
        center(text(id),x,y,32,w-28,TFT_WHITE,TFT_BLACK);
    }

    void reload()
    {
        clips.clear();
        DIR *dir = opendir(s31_recorder::directory);
        if (!dir) return;
        const time_t now=time(nullptr);
        tm today{}, yesterday{};
        localtime_r(&now,&today);
        yesterday=today;
        --yesterday.tm_mday;
        mktime(&yesterday);
        while (const auto *entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.size() < 5 || strcasecmp(name.c_str()+name.size()-4,".wav")) continue;
            const std::string path = std::string(s31_recorder::directory)+"/"+name;
            FILE *file = fopen(path.c_str(),"rb");
            if (!file) continue;
            s31_recorder::Wav wav;
            const bool valid = wav.read(file);
            fclose(file);
            if (!valid) continue;
            struct stat st{};
            if (stat(path.c_str(),&st)) continue;
            struct tm date{};
            localtime_r(&st.st_mtime,&date);
            char date_label[24]{}, hour[12]{};
            strftime(date_label,sizeof(date_label),"%Y-%m-%d",&date);
            strftime(hour,sizeof(hour),"%H:%M",&date);
            std::string day=date_label;
            if (date.tm_year==today.tm_year && date.tm_yday==today.tm_yday) day=text(TextId::RecorderToday);
            else if (date.tm_year==yesterday.tm_year && date.tm_yday==yesterday.tm_yday)
                day=text(TextId::RecorderYesterday);
            const bool call = name.rfind("call-",0) == 0;
            const bool generated = call || name.rfind("rec-",0) == 0;
            const std::string title = generated ? text(call ? TextId::RecorderCall : TextId::RecorderOrdinary)
                                                : name.substr(0,name.size()-4);
            clips.push_back({path,title,day,hour,st.st_mtime,wav.duration(),call,
                             stat(transcript_path(path).c_str(),&st) == 0});
        }
        closedir(dir);
        std::sort(clips.begin(),clips.end(),[](const Clip &a,const Clip &b) {
            return a.stamp != b.stamp ? a.stamp > b.stamp : a.path > b.path;
        });
        if (first >= clips.size()) first = 0;
    }

    void close_text()
    {
        transcript.reset();
        transcript_loading=false;
        transcript_pages.clear();
        lines.clear();
        transcript_line.clear();
    }

    void open_text_page(size_t index)
    {
        const long start=transcript_pages[index];
        if (fseek(transcript.get(),start,SEEK_SET)!=0) {
            close_text();
            notice=TextId::RecorderError;
            dirty=true;
            return;
        }
        transcript_page=index;
        transcript_pos=start;
        transcript_loading=true;
        transcript_line_width=0;
        transcript_line.clear();
        word_break=0;
        lines.clear();
        dirty=true;
    }

    void load_text()
    {
        close_text();
        transcript.reset(fopen(transcript_path(selected.path).c_str(),"rb"));
        if (!transcript) return;
        if (fseek(transcript.get(),0,SEEK_END)!=0 || (transcript_end=ftell(transcript.get()))<=0) {
            close_text();
            return;
        }
        transcript_pages.push_back(0);
        open_text_page(0);
    }

    void finish_text_line()
    {
        lines.push_back(std::move(transcript_line));
        transcript_line.clear();
        transcript_line_width=0;
        word_break=0;
    }

    void layout_text_slice()
    {
        const auto deadline=esp_timer_get_time()+8000;
        const int font=body_font(), max_width=width()-2*margin;
        const size_t capacity=page_lines();
        while (lines.size()<capacity && transcript_pos<transcript_end && esp_timer_get_time()<deadline) {
            const long start=transcript_pos;
            int ch=fgetc(transcript.get());
            if (ch==EOF) {
                close_text();
                notice=TextId::RecorderError;
                dirty=true;
                return;
            }
            ++transcript_pos;
            if (ch=='\r') continue;
            if (ch=='\n') {
                finish_text_line();
                continue;
            }

            // Read a complete UTF-8 character. Keep the file offset on a
            // character boundary so a page can be reopened independently.
            std::string glyph(1,static_cast<char>(ch));
            const int bytes=ch<0x80 ? 1 : ch>=0xc2 && ch<=0xdf ? 2 :
                            ch>=0xe0 && ch<=0xef ? 3 : ch>=0xf0 && ch<=0xf4 ? 4 : 1;
            for (int i=1;i<bytes;++i) {
                const int next=fgetc(transcript.get());
                if (next==EOF) break;
                if ((next & 0xc0)!=0x80) {
                    ungetc(next,transcript.get());
                    break;
                }
                glyph.push_back(static_cast<char>(next));
                ++transcript_pos;
            }
            if (glyph.size()!=size_t(bytes)) glyph="?";
            if (ch=='\t') glyph=" ";
            const bool space=glyph==" ";
            if (space && transcript_line.empty()) continue;
            const int advance=system_font::measure(glyph,font);
            if (!transcript_line.empty() &&
                (transcript_line_width+advance>max_width || transcript_line.size()>=512)) {
                long next_line=space ? transcript_pos : start;
                const bool ascii_word=(ch>='A' && ch<='Z') || (ch>='a' && ch<='z') ||
                                      (ch>='0' && ch<='9');
                if (ascii_word && word_break) {
                    transcript_line.resize(word_break);
                    next_line=word_next;
                }
                if (next_line!=transcript_pos && fseek(transcript.get(),next_line,SEEK_SET)!=0) {
                    close_text();
                    notice=TextId::RecorderError;
                    dirty=true;
                    return;
                }
                transcript_pos=next_line;
                finish_text_line();
                continue;
            }
            if (space && transcript_line.back()!=' ') {
                word_break=transcript_line.size();
                word_next=transcript_pos;
            }
            transcript_line+=glyph;
            transcript_line_width+=advance;
        }
        if (transcript_pos>=transcript_end && !transcript_line.empty()) finish_text_line();
        if (lines.size()<capacity && transcript_pos<transcript_end) return;
        transcript_loading=false;
        if (transcript_pos<transcript_end && transcript_pages.size()==transcript_page+1)
            transcript_pages.push_back(transcript_pos);
        dirty=true;
    }

    void draw_list()
    {
        auto &d=M5.Display;
        const auto end=next_page(first);
        for (size_t i=first; i<end; ++i) {
            const auto &clip=clips[i];
            const int y=clip_y(i,first);
            if (i==first || clip.date!=clips[i-1].date) {
                system_font::draw_left_sized(d,clip.date,margin,y-day_height+1,29);
                d.drawFastHLine(margin,y-8,width()-2*margin,TFT_BLACK);
            }
            const auto *icon=home_icon_1bpp_data(clip.call ? HomeIconId::Phone : HomeIconId::Recorder);
            draw_icon_1bpp(d,{icon,150,150,19,HOME_ICON_1BPP_DATA_SIZE,0,0},margin,y+32,
                           TFT_BLACK,TFT_WHITE,48,48);
            system_font::draw_left_sized(d,app_status_bar::fit(clip.name,width()-270,34),98,y+18,34);
            system_font::draw_left_sized(d,clip.hour+(clip.transcript ? std::string("  ")+text(TextId::RecorderSaved) : ""),98,y+70,24);
            system_font::draw_right_sized(d,format_time(clip.length),width()-66,y+40,30);
            d.drawLine(width()-53,y+46,width()-39,y+60,TFT_BLACK);
            d.drawLine(width()-39,y+60,width()-53,y+74,TFT_BLACK);
            d.drawFastHLine(margin,y+row_height-1,width()-2*margin,TFT_LIGHTGRAY);
        }
        if (clips.empty()) center(text(TextId::RecorderEmpty),width()/2,height()/2,30,width()-68);
        d.drawFastHLine(0,height()-160,width(),TFT_LIGHTGRAY);
        pill(TextId::RecorderStart,width()/2,height()-80,290);
        if (action) {
            d.fillRect(0,height()-245,width(),245,TFT_WHITE);
            d.drawFastHLine(0,height()-245,width(),TFT_BLACK);
            if (action==2) center(text(TextId::DeleteFileQuestion),width()/2,height()-187,28,width()-68);
            center(text(action==2 ? TextId::Cancel : TextId::Rename),width()/4,height()-80,32,width()/2-40);
            pill(TextId::Delete,width()*3/4,height()-80,width()/2-46);
        }
    }

    void draw_wave()
    {
        auto &d=M5.Display;
        d.fillRect(margin,wave_y,width()-2*margin,wave_height,TFT_WHITE);
        for (size_t i=0;i<waveform.size();++i) {
            const int bar=std::clamp<int>(waveform[i]*180/32768,4,180);
            const int x=margin+int(i)*(width()-2*margin-5)/int(waveform.size()-1);
            d.fillRect(x,wave_y+(wave_height-bar)/2,5,bar,TFT_BLACK);
        }
    }

    void draw_capture_tick()
    {
        auto &d=M5.Display;
        d.fillRect(0,322,width(),145,TFT_WHITE);
        center(format_time(s31_recorder::elapsed()),width()/2,394,105,width()-40);
        draw_wave();
    }

    void draw_capture()
    {
        const auto label = previous == Recording::Starting ? TextId::AiSpeechMicStarting :
                           previous == Recording::Saving ? TextId::RecorderSaving :
                           paused ? TextId::RecorderPaused : TextId::RecorderRecording;
        center(text(label),width()/2,291,32,width()-68);
        draw_capture_tick();
        const int y=height()-275, left=width()/3, right=width()*2/3;
        M5.Display.drawCircle(left,y,57,TFT_BLACK);
        M5.Display.fillCircle(right,y,57,TFT_BLACK);
        if (paused) M5.Display.fillTriangle(left-13,y-22,left-13,y+22,left+23,y,TFT_BLACK);
        else {
            M5.Display.fillRect(left-16,y-21,10,42,TFT_BLACK);
            M5.Display.fillRect(left+6,y-21,10,42,TFT_BLACK);
        }
        M5.Display.fillRect(right-19,y-19,38,38,TFT_WHITE);
        center(text(paused ? TextId::RecorderContinue : TextId::RecorderPause),left,y+88,30,width()/3);
        center(text(TextId::RecorderFinish),right,y+88,30,width()/3);
    }

    int progress_x() const
    {
        return margin+uint64_t(position)*(width()-2*margin)/std::max<uint32_t>(1,selected.length);
    }

    void draw_position()
    {
        auto &d=M5.Display;
        const int y=player_top()+53, span=width()-2*margin;
        const int x=progress_x();
        painted_x=x;
        d.fillRect(0,y-23,width(),104,TFT_WHITE);
        d.fillRect(margin,y-4,span,8,TFT_LIGHTGRAY);
        d.fillRect(margin,y-4,x-margin,8,TFT_BLACK);
        d.fillCircle(x,y,17,TFT_BLACK);
        system_font::draw_left_sized(d,format_time(position),margin,y+35,29);
        system_font::draw_right_sized(d,format_time(selected.length),width()-margin,y+35,29);
        painted_position=position/1000;
    }

    void skip_icon(int x,int y,bool forward)
    {
        auto &d=M5.Display;
        d.drawCircle(x,y,33,TFT_BLACK);
        const int arrow=x+(forward ? 22 : -22);
        d.fillRect(x-42,y-44,84,20,TFT_WHITE);
        d.drawLine(x,y-42,arrow,y-26,TFT_BLACK);
        d.drawLine(arrow,y-26,x,y-17,TFT_BLACK);
        center("3",x,y+2,31,40);
    }

    void draw_detail()
    {
        auto &d=M5.Display;
        system_font::draw_left_sized(d,selected.date+"  "+selected.hour+"  /  "+format_time(selected.length),margin,176,27);
        d.drawFastHLine(margin,246,width()-2*margin,TFT_BLACK);
        system_font::draw_left_sized(d,text(TextId::RecorderTranscript),margin,262,32);
        if (transcript) {
            system_font::draw_right_sized(d,text(TextId::RecorderSaved),width()-margin,267,25);
            if (transcript_loading) {
                center(text(TextId::Loading),width()/2,player_top()/2+80,30,width()-68);
            } else {
                const int spacing=line_height();
                for (size_t i=0;i<lines.size();++i) {
                    system_font::draw_left_sized(d,lines[i],margin,321+i*spacing,body_font());
                    // A cold SD font can take several milliseconds per glyph.
                    if ((i & 3)==3) vTaskDelay(1);
                }
            }
        } else if (job && !job->done.load()) {
            painted_progress=job->progress.load();
            center(std::string(text(TextId::AiSpeechTranscribing))+" "+std::to_string(painted_progress)+"%",
                   width()/2,player_top()/2+80,32,width()-68);
        } else {
            pill(TextId::RecorderConvert,width()/2,player_top()/2+75,300);
            center(text(TextId::AiSpeechModel),width()/2,player_top()/2+146,26,width()-68);
        }
        d.drawFastHLine(0,player_top(),width(),TFT_LIGHTGRAY);
        draw_position();
        const int y=height()-89, x=width()/2;
        d.fillCircle(x,y,58,TFT_BLACK);
        if (playing) {
            d.fillRect(x-17,y-23,11,46,TFT_WHITE);
            d.fillRect(x+6,y-23,11,46,TFT_WHITE);
        } else d.fillTriangle(x-14,y-25,x-14,y+25,x+26,y,TFT_WHITE);
        skip_icon(width()/4,y,false);
        skip_icon(width()*3/4,y,true);
    }

    void draw()
    {
        auto &d=M5.Display;
        d.startWrite();
        d.setEpdMode(epd_mode_t::epd_text);
        d.fillScreen(TFT_WHITE);
        draw_header(text(TextId::Recorder));
        d.drawLine(32,nav_y,64,nav_y,TFT_BLACK);
        d.drawLine(32,nav_y,48,nav_y-15,TFT_BLACK);
        d.drawLine(32,nav_y,48,nav_y+15,TFT_BLACK);
        const auto title=page==Page::List ? text(TextId::RecorderAll) :
                         page==Page::Capture ? text(TextId::RecorderOrdinary) : selected.name.c_str();
        system_font::draw_left_sized(d,app_status_bar::fit(title,width()-116,36),95,nav_y-23,36);
        if (page==Page::List) draw_list();
        else if (page==Page::Capture) draw_capture();
        else draw_detail();
        if (notice!=TextId::Count) center(text(notice),width()/2,
            page==Page::Detail ? player_top()-25 : height()-192,26,width()-36);
        if (keyboard.visible()) keyboard.draw();
        d.display();
        d.endWrite();
        dirty=false;
    }

    void stop_player()
    {
        if (page == Page::Detail && s31_recorder::is_playing()) audio_radio_stop();
        playing=false;
        dragging=seek_pending=false;
    }

    void start_recording()
    {
        if (s31_recorder::start()!=ESP_OK) { notice=TextId::AiSpeechMicFailed; return; }
        page=Page::Capture;
        previous=Recording::Starting;
        capturing=true;
        paused=false;
        waveform.fill(0);
    }

    void change_position(int64_t value)
    {
        position=std::clamp<int64_t>(value,0,selected.length);
        seek_pending=s31_recorder::seek(position);
    }

    void toggle_play()
    {
        esp_err_t result;
        if (playing) {
            result=audio_radio_pause();
            if (result==ESP_OK) playing=false;
        } else {
            if (s31_recorder::is_playing() && audio_radio_get_state()==AUDIO_PLAYBACK_PAUSED) result=audio_radio_resume();
            else result=s31_recorder::play(selected.path.c_str(),position>=selected.length ? 0 : position);
            if (result==ESP_OK) { if (position>=selected.length) position=0; playing=true; }
        }
        if (result!=ESP_OK) notice=TextId::RecorderError;
    }

    void start_transcribing()
    {
        job=std::make_shared<TranscriptJob>();
        job->source=selected.path;
        auto *arg=new (std::nothrow) std::shared_ptr<TranscriptJob>(job);
        if (!arg || xTaskCreate(transcript_task,"rec_asr",12288,arg,3,nullptr)!=pdPASS) {
            delete arg;
            job.reset();
            notice=TextId::RecorderError;
        }
    }

    void begin_rename()
    {
        action=0;
        TextInputOptions options;
        options.title=text(TextId::Rename);
        options.initial_text=selected.name;
        options.submit_label=text(TextId::Rename);
        options.max_bytes=160;
        options.start_in_chinese=true;
        options.text_refresh=true;
        keyboard.open(options,[this](const std::string &name) {
            const auto next=std::string(s31_recorder::directory)+"/"+name+".wav";
            const auto old=transcript_path(selected.path), sidecar=transcript_path(next);
            struct stat st{};
            if (next!=selected.path) {
                if (name.empty() || name.find_first_of("/\\:*?\"<>|")!=std::string::npos ||
                    stat(next.c_str(),&st)==0 || stat(sidecar.c_str(),&st)==0) {
                    notice=TextId::RenameFailed;
                } else if (rename(selected.path.c_str(),next.c_str())!=0) {
                    notice=TextId::RenameFailed;
                } else if (selected.transcript && rename(old.c_str(),sidecar.c_str())!=0) {
                    rename(next.c_str(),selected.path.c_str());
                    notice=TextId::RenameFailed;
                }
            }
            reload();
            dirty=true;
        },[this]{dirty=true;});
    }

    bool back()
    {
        if (action) { action=0; dirty=true; return true; }
        if (capturing) { s31_recorder::stop(); return true; }
        if (page==Page::Detail) {
            if (job) job->canceled.store(true);
            stop_player();
            close_text();
            page=Page::List;
            reload();
            dirty=true;
            return true;
        }
        ActivityManager::instance().pop();
        return true;
    }

    void update_drag()
    {
        const auto touch=touch_input_contact();
        if (touch.down && touch.sequence!=contact_sequence && !touch.gesture_claimed) {
            contact_sequence=touch.sequence;
            if (touch.start_x >= margin-20 && touch.start_x <= width()-margin+20 &&
                std::abs(touch.start_y-(player_top()+53))<=44) {
                touch_input_claim_contact();
                dragging=true;
            }
        }
        if (!dragging) return;
        const uint32_t target=uint64_t(std::clamp(touch.x-margin,0,width()-2*margin))*selected.length/(width()-2*margin);
        if (touch.down) position=target;
        else {
            dragging=false;
            change_position(position);
            painted_position=UINT32_MAX;
        }
    }

    void update_playback()
    {
        if (!playing) return;
        audio_radio_service_output();
        const auto state=audio_radio_get_state();
        uint32_t elapsed=0,total=0;
        if (state!=AUDIO_PLAYBACK_PLAYING) {
            playing=false;
            if (state==AUDIO_PLAYBACK_FINISHED && !seek_pending) position=selected.length;
            seek_pending=false;
            if (state==AUDIO_PLAYBACK_ERROR) notice=TextId::RecorderError;
            dirty=true;
        } else if (!dragging && audio_radio_get_file_timing(&elapsed,&total)==ESP_OK) {
            if (!seek_pending || std::abs(int64_t(elapsed)-position)<850) {
                seek_pending=false;
                position=std::min(elapsed,selected.length);
            }
        }
    }

public:
    void on_create() override { reload(); draw(); }
    void on_show() override
    {
        if (presented) { if(page==Page::List) reload(); dirty=true; }
        presented=true;
    }
    void on_hide() override
    {
        if (capturing) s31_recorder::stop();
        if (job) job->canceled.store(true);
        stop_player();
    }
    ~RecorderActivity() override { on_hide(); }
    bool allow_system_back() const override { return false; }
    bool can_standby() const override { return !capturing && !job; }
    void on_standby_resume() override { dirty=true; }

    void loop() override
    {
        const uint32_t now=lgfx::millis();
        if ((capturing || playing || job) && now-last_activity>=1000) {
            mypaper::board::s31::standby::note_user_activity();
            last_activity=now;
        }
        if (capturing) {
            const auto state=s31_call_audio::recording_state();
            if (state!=previous) { previous=state; dirty=true; }
            if (state==Recording::Idle || state==Recording::Failed) {
                capturing=false;
                page=Page::List;
                first=0;
                reload();
                if (state==Recording::Failed) notice=TextId::AiSpeechMicFailed;
            }
        }
        if (job && job->done.load()) {
            if (page==Page::Detail && selected.path==job->source) {
                if (job->result==TextId::RecorderSaved) load_text();
                else notice=job->result;
                dirty=true;
            } else if (page==Page::List) { reload(); dirty=true; }
            job.reset();
        }
        if (page==Page::Detail) {
            if (transcript_loading && !touch_input_needs_fast_poll() && !M5.Display.displayBusy()) {
                layout_text_slice();
                vTaskDelay(1);
            }
            if (!keyboard.visible()) update_drag();
            update_playback();
            if (job && painted_progress!=job->progress.load()) dirty=true;
        }
        if (M5.Display.displayBusy()) return;
        if (dirty && !touch_input_needs_fast_poll()) { draw(); return; }
        const bool tick=capturing && previous==Recording::Active && !paused && now-last_tick>=1000;
        if (!keyboard.visible() && (tick || (page==Page::Detail &&
               (painted_position!=position/1000 || (dragging && std::abs(painted_x-progress_x())>=5)) &&
               (!dragging || now-last_tick>=220)))) {
            auto &d=M5.Display;
            d.startWrite();
            d.setEpdMode(epd_mode_t::epd_text);
            if (tick) {
                std::move(waveform.begin()+1,waveform.end(),waveform.begin());
                waveform.back()=s31_recorder::peak();
                draw_capture_tick();
                d.display(0,322,width(),wave_y+wave_height-322);
            } else {
                draw_position();
                d.display(0,player_top()+28,width(),109);
            }
            d.endWrite();
            last_tick=now;
        }
        if (!keyboard.visible()) StatusBarActivity::loop();
    }

    bool on_key(int key) override
    {
        if (keyboard.visible()) return keyboard.handle_key(key);
        return key==APP_KEY_BACK && back();
    }

    bool on_touch(const TouchEvent &event) override
    {
        if (keyboard.visible()) return keyboard.handle_touch(event);
        if (status_bar_touch(event)) return true;
        const bool tap=event.type==TouchEventType::Tap;
        if (event.type==TouchEventType::Back || (tap && app_status_bar_layout::back_hit(event.x,event.y))) return back();
        notice=TextId::Count;
        if (page==Page::List) {
            if (action) {
                if (tap && event.y>=height()-145) {
                    if (event.x<width()/2) { if (action==1) begin_rename(); else action=0; }
                    else if (action==1) action=2;
                    else {
                        if (remove(selected.path.c_str())==0) remove(transcript_path(selected.path).c_str());
                        else notice=TextId::RecorderError;
                        action=0;
                        reload();
                    }
                } else if (tap) action=0;
            } else if (tap && event.y>=height()-160) start_recording();
            else if (event.type==TouchEventType::SwipeUp && next_page(first)<clips.size()) first=next_page(first);
            else if (event.type==TouchEventType::SwipeDown) {
                size_t start=0;
                while (next_page(start)<first) start=next_page(start);
                first=start;
            } else if ((tap || event.type==TouchEventType::LongPress) && event.y>=list_top) {
                size_t index=first;
                const auto end=next_page(first);
                for (;index<end;++index) {
                    const int y=clip_y(index,first);
                    if (event.y>=y && event.y<y+row_height) break;
                }
                if (index==end) return false;
                if (!tap && job) return true;
                selected=clips[index];
                if (!tap) action=1;
                else {
                    page=Page::Detail;
                    position=0;
                    load_text();
                }
            } else return false;
        } else if (page==Page::Capture) {
            if (!tap || event.y<height()-360 || event.y>height()-132) return false;
            if (event.x>=width()/2) s31_recorder::stop();
            else if (previous==Recording::Active) { paused=!paused; s31_recorder::pause(paused); }
        } else {
            if (event.start_y<player_top() && transcript && !transcript_loading &&
                event.type==TouchEventType::SwipeUp && transcript_page+1<transcript_pages.size())
                open_text_page(transcript_page+1);
            else if (event.start_y<player_top() && transcript && !transcript_loading &&
                     event.type==TouchEventType::SwipeDown && transcript_page>0)
                open_text_page(transcript_page-1);
            else if (tap && event.y>=height()-155) {
                if (event.x<width()*3/8) change_position(int64_t(position)-3000);
                else if (event.x>width()*5/8) change_position(int64_t(position)+3000);
                else toggle_play();
            } else if (tap && std::abs(event.y-(player_top()+53))<=38) {
                change_position(uint64_t(std::clamp(event.x-margin,0,width()-2*margin))*selected.length/(width()-2*margin));
            } else if (tap && !transcript && !job && std::abs(event.y-(player_top()/2+75))<=50)
                start_transcribing();
            else return false;
        }
        dirty=true;
        return true;
    }
};
}

void launch_recorder()
{
    ActivityManager::instance().push(new RecorderActivity());
}
