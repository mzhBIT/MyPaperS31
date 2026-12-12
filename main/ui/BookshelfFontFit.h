#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <sdkconfig.h>
#if CONFIG_IDF_TARGET_ESP32S31
#include <esp_heap_caps.h>
#include <memory>
#include <new>
#endif

namespace bookshelf_font_fit {
constexpr int estimate(int px, int width, int measured) {
    return std::max(8, std::min(px-1, int(int64_t(px)*width/measured)-1));
}
// Survives activity destruction. Key by font generation, full translated text,
// preferred size and available width; no SD font handles are held here.
class Cache {
    struct Entry {
        std::string text;
        uint32_t generation = 0;
        int preferred = 0, width = 0, result = 0;
    };
    struct Storage {
        std::array<Entry,32> entries{};
        unsigned next = 0;
    };
#if CONFIG_IDF_TARGET_ESP32S31
    struct FreeStorage {
        void operator()(Storage *value) const {
            value->~Storage();
            heap_caps_free(value);
        }
    };
    std::unique_ptr<Storage, FreeStorage> storage;
    Storage *get_storage() {
        if (!storage) {
            void *memory = heap_caps_malloc(sizeof(Storage), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (memory) storage.reset(new (memory) Storage{});
        }
        return storage.get();
    }
#else
    Storage storage;
    Storage *get_storage() { return &storage; }
#endif
public:
    template<class Measure>
    int fit(const std::string &text, int preferred, int width,
            uint32_t generation, Measure measure) {
        auto *state = get_storage();
        if (state) {
            for (const auto &e : state->entries)
                if (e.result && e.generation==generation && e.preferred==preferred
                 && e.width==width && e.text==text) return e.result;
        }
        int px=preferred;
        // At most three distinct-size measurements, rather than N one-pixel
        // decrements. A 1px safety margin absorbs hinting/rounding differences.
        for (int attempt=0; attempt<3; ++attempt) {
            const int measured=measure(text,px);
            if (measured<=width || px<=8) break;
            px=attempt==2 ? 8 : estimate(px,width,measured);
        }
        if (state) {
            state->entries[state->next]={text,generation,preferred,width,px};
            state->next=(state->next+1)%state->entries.size();
        }
        return px;
    }
};
}
