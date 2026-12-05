#include "renderer/DocumentLayout.h"

#include <algorithm>
#include <string_view>
#include <utility>

namespace document_layout {

static int line_extent(const text_layout::Line &line, const Block &block, int base)
{
    return std::max(1, inline_style::scaled(base,
        inline_style::max_font_scale(block.styles, line.byte_start, line.byte_end)));
}
namespace {

struct Builder {
    explicit Builder(const Options &layout_options)
        : options(layout_options)
    {
    }

    const Options &options;
    Pages pages;
    Page page;
    int used_height = 0;

    void finish_page()
    {
        while (!page.empty() && page.back().type == PageItemType::Space) {
            used_height -= page.back().height;
            page.pop_back();
        }
        if (!page.empty()) pages.push_back(std::move(page));
        page.clear();
        used_height = 0;
    }

    void ensure_space(int height)
    {
        if (!page.empty() && used_height + height > options.content_height) {
            finish_page();
        }
    }

    void add_space(uint64_t position, int height)
    {
        // Suppress top-of-page and trailing blank lines.
        if (page.empty()) return;
        PageItem item;
        item.type = PageItemType::Space;
        item.height = std::max(0, height);
        if (item.height == 0) return;
        item.content_position = position;
        ensure_space(item.height);
        if (!page.empty()) {
            int added_height = item.height;
            page.push_back(std::move(item));
            used_height += added_height;
        }
    }

    void add_text(const text_layout::Line &line, const Block &block, ParagraphAlignment alignment)
    {
        if (line.text.empty()) {
            if (line.hard_break) add_space(block.content_position + line.byte_start,
                                           options.line_height);
            return;
        }
        PageItem item;
        item.type = PageItemType::Text;
        item.text = line.text;
        item.soft_wrap = !line.paragraph_last && !line.hard_break;
        item.height = line_extent(line, block, options.line_height);
        if (!block.source_points.empty()) {
            auto point = std::upper_bound(block.source_points.begin(), block.source_points.end(),
                line.byte_start, [](size_t value, const script_conversion::Point &p) {
                    return value < p.display;
                });
            if (point != block.source_points.begin()) --point;
            item.content_position = block.content_position + point->source +
                                    line.byte_start - point->display;
            if (!block.source_text.empty()) {
                const size_t start = point->source + line.byte_start - point->display;
                auto finish = std::lower_bound(block.source_points.begin(), block.source_points.end(),
                    line.byte_end, [](const script_conversion::Point &p, size_t value) {
                        return p.display < value;
                    });
                const size_t end = finish == block.source_points.end()
                    ? block.source_text.size() : finish->source;
                if (end > start && start < block.source_text.size()) {
                    item.source_text = block.source_text.substr(start, end - start);
                }
            }
        } else {
            item.content_position = block.content_position + line.byte_start;
        }
        item.justify = line.justify &&
            (alignment == ParagraphAlignment::Automatic || alignment == ParagraphAlignment::Justify);
        item.x_offset = line.x_offset;
        item.width = std::max(1, options.content_width - line.x_offset);
        item.alignment = alignment;
        // TextLayout removes soft hyphens and can append a visible hyphen at
        // a break. Translate source offsets to the resulting display bytes.
        std::vector<size_t> soft_hyphens;
        const auto source_line = std::string_view(block.text).substr(
            line.byte_start, line.byte_end - line.byte_start);
        for (size_t pos = source_line.find("\xC2\xAD"); pos != std::string_view::npos;
             pos = source_line.find("\xC2\xAD", pos + 2)) {
            soft_hyphens.push_back(line.byte_start + pos);
        }
        auto display_byte = [&](size_t source) {
            const size_t removed = std::lower_bound(soft_hyphens.begin(), soft_hyphens.end(), source) -
                                   soft_hyphens.begin();
            return source - line.byte_start - 2 * removed;
        };
        const bool added_hyphen = item.text.size() > display_byte(line.byte_end);
        for (const auto &ref : block.footnotes) {
            const size_t start = std::max(ref.byte_start, line.byte_start);
            const size_t end = std::min(ref.byte_end, line.byte_end);
            if (start >= end) continue;
            PageItem::FootnoteRef line_ref;
            line_ref.byte_start = display_byte(start);
            line_ref.byte_end = display_byte(end);
            if (line_ref.byte_start >= line_ref.byte_end) continue;
            line_ref.target = ref.target;
            line_ref.content = ref.content;
            line_ref.kind = ref.kind;
            item.footnotes.push_back(std::move(line_ref));
        }
        for (const auto &span : block.styles) {
            const size_t start = std::max(span.byte_start, line.byte_start);
            const size_t end = std::min(span.byte_end, line.byte_end);
            if (start >= end || (span.flags == inline_style::None && !span.font_scale)) continue;
            inline_style::Span line_span = span;
            line_span.byte_start = display_byte(start);
            line_span.byte_end = display_byte(end);
            if (added_hyphen && end == line.byte_end) ++line_span.byte_end;
            if (line_span.byte_start >= line_span.byte_end) continue;
            item.styles.push_back(line_span);
        }
        // Exact touch geometry for a justified substring would require the
        // renderer's per-gap expansion map. Footnote lines are rare; retain
        // their natural spacing so the visible marker and hit box agree.
        if (!item.footnotes.empty()) item.justify = false;
        ensure_space(item.height);
        used_height += item.height;
        page.push_back(std::move(item));
    }

    void add_fallback_text(uint64_t position)
    {
        if (!options.image_fallback_text || !options.image_fallback_text[0]) return;
        text_layout::Line line;
        line.text = options.image_fallback_text;
        Block fallback;
        fallback.content_position = position;
        add_text(line, fallback, ParagraphAlignment::Automatic);
    }

    void add_rule(uint64_t position)
    {
        PageItem item;
        item.type = PageItemType::HorizontalRule;
        item.height = options.line_height;
        item.content_position = position;
        ensure_space(item.height);
        page.push_back(std::move(item));
        used_height += options.line_height;
    }

    void add_image(const Block &block)
    {
        ImageInfo source;
        if (!options.resolve_image ||
            !options.resolve_image(options.image_context, block.resource, &source) ||
            source.width <= 0 || source.height <= 0) {
            add_fallback_text(block.content_position);
            return;
        }

        int declared_width = block.image_width;
        int declared_height = block.image_height;
        if (options.ignore_tiny_declared_image_size) {
            const bool large_page_image =
                source.width >= std::max(300, options.content_width / 2) &&
                source.height >= source.width;
            const bool tiny_width = declared_width > 0 &&
                                    declared_width < std::max(48, options.content_width / 6);
            const bool tiny_height = declared_height > 0 &&
                                     declared_height < std::max(48, options.content_height / 8);
            if (large_page_image && (tiny_width || tiny_height)) {
                declared_width = 0;
                declared_height = 0;
            }
        }

        int preferred_width = options.content_width;
        int preferred_height = options.content_height;
        if (declared_width > 0) {
            preferred_width = std::min(preferred_width, declared_width);
        }
        if (declared_height > 0) {
            preferred_height = std::min(preferred_height, declared_height);
        }

        PageItem item;
        item.type = PageItemType::Image;
        item.resource = block.resource;
        item.content_position = block.content_position;
        item.source_width = source.width;
        item.source_height = source.height;
        item.declared_width = block.image_width;
        item.declared_height = block.image_height;
        fit_image_box(source.width, source.height,
                      preferred_width, preferred_height,
                      options.allow_image_upscale,
                      &item.width, &item.height, &item.scale);

        item.remaining_height = std::max(0, options.content_height - used_height);
        const bool enough_remainder =
            item.remaining_height * 100 >
            options.content_height * options.image_fit_remaining_percent;
        if (!page.empty() && item.height > item.remaining_height && enough_remainder) {
            int remainder_limit = std::min(preferred_height, item.remaining_height);
            fit_image_box(source.width, source.height,
                          preferred_width, remainder_limit,
                          options.allow_image_upscale,
                          &item.width, &item.height, &item.scale);
            item.fitted_current_page = true;
        }

        ensure_space(item.height);
        page.push_back(std::move(item));
        used_height += page.back().height;
    }
};

} // namespace

static void relax_decorative_heading_breaks(std::vector<Block> *blocks)
{
    if (!blocks) return;

    bool text_seen_since_boundary = false;
    for (auto &block : *blocks) {
        if (block.type == BlockType::PageBreak) {
            text_seen_since_boundary = false;
            continue;
        }

        if (block.type == BlockType::Paragraph) {
            if (block.heading && block.page_break_before &&
                !text_seen_since_boundary) {
                block.page_break_before = false;
            }
            if (!block.text.empty()) {
                text_seen_since_boundary = true;
            }
            continue;
        }

        // Images and horizontal rules before the first text block are treated
        // as chapter ornaments.  They should not force the following heading
        // to start on a fresh page by themselves.
    }
}

void fit_image_box(int source_width, int source_height,
                   int max_width, int max_height,
                   bool allow_upscale,
                   int *draw_width, int *draw_height, float *scale)
{
    if (draw_width) *draw_width = std::max(0, max_width);
    if (draw_height) *draw_height = std::max(0, max_height);
    if (scale) *scale = 1.0f;
    if (source_width <= 0 || source_height <= 0 || max_width <= 0 || max_height <= 0) return;

    float fitted_scale = allow_upscale
                       ? (float)max_width / (float)source_width
                       : 1.0f;
    if ((int)(source_width * fitted_scale) > max_width) {
        fitted_scale = (float)max_width / (float)source_width;
    }
    if ((int)(source_height * fitted_scale) > max_height) {
        fitted_scale = (float)max_height / (float)source_height;
    }
    if (fitted_scale <= 0.0f) fitted_scale = 1.0f;

    if (scale) *scale = fitted_scale;
    if (draw_width) *draw_width = std::max(1, (int)(source_width * fitted_scale));
    if (draw_height) *draw_height = std::max(1, (int)(source_height * fitted_scale));
}

Pages paginate(const std::vector<Block> &blocks, const Options &options)
{
    if (options.vertical) {
        // The existing builder's width is the line-breaking axis and its
        // height is the page-advance axis. Transpose those axes for columns;
        // convert image boxes back to physical screen coordinates afterward.
        struct ImageResolver {
            ResolveImageFn callback;
            void *context;
        } resolver{options.resolve_image, options.image_context};
        Options rotated = options;
        std::swap(rotated.content_width, rotated.content_height);
        rotated.vertical = false;
        rotated.image_context = &resolver;
        rotated.resolve_image = [](void *context, const std::string &resource,
                                    ImageInfo *info) -> bool {
            auto *r = static_cast<ImageResolver *>(context);
            if (!r->callback || !r->callback(r->context, resource, info)) return false;
            std::swap(info->width, info->height);
            return true;
        };
        std::vector<Block> rotated_blocks;
        rotated_blocks.reserve(blocks.size() + 8);
        for (auto block : blocks) {
            if (block.type == BlockType::Image) {
                // Keep a picture on one physical page rather than squeezing
                // it into the narrow strip left by preceding columns.
                std::swap(block.image_width, block.image_height);
                block.page_break_before = true;
                rotated_blocks.push_back(std::move(block));
                Block break_after;
                break_after.type = BlockType::PageBreak;
                rotated_blocks.push_back(std::move(break_after));
            } else {
                rotated_blocks.push_back(std::move(block));
            }
        }
        Pages result = paginate(rotated_blocks, rotated);
        for (auto &page : result) {
            for (auto &item : page) {
                item.vertical = true;
                if (item.type == PageItemType::Image) {
                    std::swap(item.width, item.height);
                    std::swap(item.source_width, item.source_height);
                    std::swap(item.declared_width, item.declared_height);
                }
            }
        }
        return result;
    }
    std::vector<Block> normalized_blocks = blocks;
    relax_decorative_heading_breaks(&normalized_blocks);

    Builder builder(options);
    if (options.content_width <= 0 || options.content_height <= 0 ||
        options.line_height <= 0 || !options.layout_paragraph) {
        builder.pages.push_back(Page());
        return builder.pages;
    }

    int pending_blank_lines = 0;
    int pending_paragraph_spacing = 0;
    for (size_t block_index = 0; block_index < normalized_blocks.size(); ++block_index) {
        const Block &block = normalized_blocks[block_index];
        int gap_lines = std::max(pending_blank_lines, block.blank_before);
        int gap_height = std::max(gap_lines * options.line_height,
                                  pending_paragraph_spacing);

        if (block.page_break_before && !builder.page.empty()) builder.finish_page();
        if (block.type == BlockType::PageBreak) {
            builder.finish_page();
            pending_blank_lines = block.blank_after;
            pending_paragraph_spacing = 0;
            continue;
        } else if (block.type == BlockType::HorizontalRule) {
            builder.add_space(block.content_position, gap_height);
            builder.add_rule(block.content_position);
        } else if (block.type == BlockType::Image) {
            builder.add_space(block.content_position, gap_height);
            builder.add_image(block);
        } else {
            auto alignment = block.alignment;
            if (alignment == ParagraphAlignment::Automatic && (block.heading || block.heading_level > 0))
                alignment = ParagraphAlignment::Center;
            const bool positioned = alignment == ParagraphAlignment::Center ||
                                    alignment == ParagraphAlignment::End;
            int indent = block.allow_first_line_indent && !positioned
                       ? std::max(0, options.first_line_indent)
                       : 0;
            std::vector<text_layout::Line> wrapped =
                options.layout_styled_paragraph && !block.styles.empty()
                    ? options.layout_styled_paragraph(options.text_context, block.text,
                                                      block.styles, options.content_width, indent)
                    : options.layout_paragraph(options.text_context, block.text,
                                               options.content_width, indent);

            int protected_lines = std::min<int>(
                std::max(1, options.orphan_lines), (int)wrapped.size());
            if (block.heading) {
                int following_gap = block.blank_after;
                bool followed_by_text = false;
                if (block_index + 1 < normalized_blocks.size()) {
                    following_gap = std::max(following_gap,
                                             normalized_blocks[block_index + 1].blank_before);
                    followed_by_text = normalized_blocks[block_index + 1].type == BlockType::Paragraph;
                }
                protected_lines = (int)wrapped.size();
                if (followed_by_text) {
                    protected_lines += following_gap +
                                       std::max(0, options.heading_following_lines);
                }
            }

            const size_t count = std::min(wrapped.size(), static_cast<size_t>(protected_lines));
            int protected_height = gap_height + (protected_lines - static_cast<int>(count)) * options.line_height;
            for (size_t i = 0; i < count && protected_height < options.content_height; ++i)
                protected_height += line_extent(wrapped[i], block, options.line_height);
            protected_height = std::min(options.content_height, protected_height);
            builder.ensure_space(protected_height);
            builder.add_space(block.content_position, gap_height);

            size_t line_index = 0;
            while (line_index < wrapped.size()) {
                builder.ensure_space(line_extent(wrapped[line_index], block, options.line_height));
                const size_t remaining = wrapped.size() - line_index;
                int take = 0;
                int available = options.content_height - builder.used_height;
                while (static_cast<size_t>(take) < remaining) {
                    const int extent = line_extent(wrapped[line_index + take], block, options.line_height);
                    if (extent > available) break;
                    available -= extent;
                    ++take;
                }
                take = std::max(1, take);
                int leftover = (int)remaining - take;
                int min_widow = std::max(1, options.widow_lines);
                if (leftover > 0 && leftover < min_widow && take > 1) {
                    int move = std::min(take - 1, min_widow - leftover);
                    take -= move;
                }

                for (int n = 0; n < take && line_index < wrapped.size();
                     ++n, ++line_index) {
                    builder.add_text(wrapped[line_index], block, alignment);
                }
                if (line_index < wrapped.size()) builder.finish_page();
            }
        }
        pending_blank_lines = block.blank_after;
        pending_paragraph_spacing = block.paragraph_spacing_after
                                  ? options.line_height *
                                        std::max(0, options.paragraph_spacing_percent) / 100
                                  : 0;
    }

    builder.finish_page();
    if (builder.pages.empty()) builder.pages.push_back(Page());
    return builder.pages;
}

} // namespace document_layout
