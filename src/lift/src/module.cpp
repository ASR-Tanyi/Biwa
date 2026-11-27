// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/lift/module.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <span>
#include <string_view>
#include <utility>

#include "biwa/nx/storage.h"

namespace biwa::lift {
namespace {

// .dynamic tags.
constexpr std::uint64_t kDtNull = 0;
constexpr std::uint64_t kDtPltRelSz = 2;
constexpr std::uint64_t kDtHash = 4;
constexpr std::uint64_t kDtStrTab = 5;
constexpr std::uint64_t kDtSymTab = 6;
constexpr std::uint64_t kDtRela = 7;
constexpr std::uint64_t kDtRelaSz = 8;
constexpr std::uint64_t kDtRelaEnt = 9;
constexpr std::uint64_t kDtStrSz = 10;
constexpr std::uint64_t kDtSymEnt = 11;
constexpr std::uint64_t kDtRelSz = 18;
constexpr std::uint64_t kDtPltRel = 20;
constexpr std::uint64_t kDtJmpRel = 23;
constexpr std::uint64_t kDtRelrSz = 35;
constexpr std::uint64_t kDtRelr = 36;
constexpr std::uint64_t kDtRelrEnt = 37;
constexpr std::uint64_t kDtGnuHash = 0x6FFFFEF5;

constexpr std::uint64_t kSymbolSize = 24;  // Elf64_Sym
constexpr std::uint64_t kRelaSize = 24;    // Elf64_Rela

using Tags = std::map<std::uint64_t, std::uint64_t>;

// The image with bounds-checked reads.
class Image {
   public:
    explicit Image(std::span<const std::byte> bytes) : bytes_(bytes) {}

    [[nodiscard]] bool Fits(std::uint64_t offset, std::uint64_t size) const {
        return nx::RangeFits(offset, size, bytes_.size());
    }

    // Reads a T at `offset`, which the caller has checked with Fits.
    template <class T>
    [[nodiscard]] T Load(std::uint64_t offset) const {
        T value{};
        std::memcpy(&value, bytes_.data() + offset, sizeof(T));
        return value;
    }

    [[nodiscard]] std::string_view Text(std::uint64_t offset, std::uint64_t size) const {
        return {reinterpret_cast<const char*>(bytes_.data() + offset), static_cast<std::size_t>(size)};
    }

   private:
    std::span<const std::byte> bytes_;
};

// The .dynamic entries up to DT_NULL, by tag (the first of each).
Result<Tags> ReadDynamic(const Image& image, std::uint64_t offset) {
    Tags tags;
    for (std::uint64_t at = offset;; at += 16) {
        if (!image.Fits(at, 16)) {
            return Fail(Errc::kCorrupt, "the dynamic section runs past the image");
        }
        const auto tag = image.Load<std::uint64_t>(at);
        if (tag == kDtNull) {
            return tags;
        }
        tags.emplace(tag, image.Load<std::uint64_t>(at + 8));
    }
}

std::uint64_t Tag(const Tags& tags, std::uint64_t tag) {
    const auto it = tags.find(tag);
    return it == tags.end() ? 0 : it->second;
}

// A table the dynamic section points to: address and size tags, the entry size it must have.
// Empty when the address tag is absent.
Result<Range> Table(const Image& image, const Tags& tags, std::uint64_t address_tag, std::uint64_t size_tag,
                    std::uint64_t entry_tag, std::uint64_t entry_size, std::string_view what) {
    if (!tags.contains(address_tag)) {
        return Range{};
    }
    const std::uint64_t address = Tag(tags, address_tag);
    const std::uint64_t size = Tag(tags, size_tag);
    if (!image.Fits(address, size) || size % entry_size != 0) {
        return Failf(Errc::kCorrupt, "the {} table ({:#x} bytes at {:#x}) does not fit", what, size, address);
    }
    if (entry_tag != kDtNull && tags.contains(entry_tag) && Tag(tags, entry_tag) != entry_size) {
        return Failf(Errc::kCorrupt, "the {} entries are {} bytes, not {}", what, Tag(tags, entry_tag), entry_size);
    }
    return Range{address, address + size};
}

// The number of dynamic symbols, from DT_HASH's chain count, the highest index DT_GNU_HASH
// reaches, or (with neither) the distance from .dynsym to .dynstr.
Result<std::uint64_t> SymbolCount(const Image& image, const Tags& tags) {
    if (tags.contains(kDtHash)) {
        const std::uint64_t hash = Tag(tags, kDtHash);
        if (!image.Fits(hash, 8)) {
            return Fail(Errc::kCorrupt, "DT_HASH is outside the image");
        }
        return image.Load<std::uint32_t>(hash + 4);
    }
    if (tags.contains(kDtGnuHash)) {
        const std::uint64_t hash = Tag(tags, kDtGnuHash);
        if (!image.Fits(hash, 16)) {
            return Fail(Errc::kCorrupt, "DT_GNU_HASH is outside the image");
        }
        const std::uint64_t buckets_count = image.Load<std::uint32_t>(hash);
        const std::uint64_t first = image.Load<std::uint32_t>(hash + 4);
        const std::uint64_t buckets = hash + 16 + std::uint64_t{8} * image.Load<std::uint32_t>(hash + 8);
        const std::uint64_t chains = buckets + 4 * buckets_count;
        if (!image.Fits(buckets, 4 * buckets_count)) {
            return Fail(Errc::kCorrupt, "DT_GNU_HASH's buckets are outside the image");
        }
        std::uint64_t count = first;
        for (std::uint64_t b = 0; b < buckets_count; ++b) {
            std::uint64_t index = image.Load<std::uint32_t>(buckets + 4 * b);
            if (index == 0) {
                continue;  // an empty bucket
            }
            if (index < first) {
                return Fail(Errc::kCorrupt, "DT_GNU_HASH has a bucket below its first symbol");
            }
            // The chain ends at the entry whose low bit is set.
            for (;; ++index) {
                const std::uint64_t at = chains + 4 * (index - first);
                if (!image.Fits(at, 4)) {
                    return Fail(Errc::kCorrupt, "DT_GNU_HASH's chains run past the image");
                }
                if ((image.Load<std::uint32_t>(at) & 1) != 0) {
                    break;
                }
            }
            count = std::max(count, index + 1);
        }
        return count;
    }
    const std::uint64_t symtab = Tag(tags, kDtSymTab);
    const std::uint64_t strtab = Tag(tags, kDtStrTab);
    if (strtab <= symtab) {
        return Fail(Errc::kCorrupt, "no hash table gives the number of dynamic symbols");
    }
    return (strtab - symtab) / kSymbolSize;
}

Result<std::vector<Symbol>> ReadSymbols(const Image& image, const Tags& tags) {
    if (!tags.contains(kDtSymTab) || !tags.contains(kDtStrTab)) {
        return Fail(Errc::kCorrupt, "the dynamic section has no symbol or string table");
    }
    if (tags.contains(kDtSymEnt) && Tag(tags, kDtSymEnt) != kSymbolSize) {
        return Failf(Errc::kCorrupt, "the symbols are {} bytes, not {}", Tag(tags, kDtSymEnt), kSymbolSize);
    }
    const std::uint64_t strings = Tag(tags, kDtStrTab);
    const std::uint64_t strings_size = Tag(tags, kDtStrSz);
    if (!image.Fits(strings, strings_size)) {
        return Fail(Errc::kCorrupt, "the dynamic string table does not fit");
    }
    const std::string_view all_names = image.Text(strings, strings_size);
    const auto count = SymbolCount(image, tags);
    if (!count) {
        return std::unexpected(count.error());
    }
    const std::uint64_t symtab = Tag(tags, kDtSymTab);
    if (*count > (std::uint64_t{1} << 32) || !image.Fits(symtab, *count * kSymbolSize)) {
        return Failf(Errc::kCorrupt, "{} dynamic symbols do not fit", *count);
    }
    std::vector<Symbol> symbols(*count);
    for (std::uint64_t i = 0; i < *count; ++i) {
        const std::uint64_t at = symtab + i * kSymbolSize;
        const auto name = image.Load<std::uint32_t>(at);
        const std::size_t end = all_names.find('\0', name);
        if (name >= all_names.size() || end == std::string_view::npos) {
            return Failf(Errc::kCorrupt, "symbol {}'s name is outside the string table", i);
        }
        Symbol& symbol = symbols[i];
        symbol.name = all_names.substr(name, end - name);
        const auto info = image.Load<std::uint8_t>(at + 4);
        symbol.type = info & 0xF;
        symbol.binding = info >> 4;
        symbol.defined = image.Load<std::uint16_t>(at + 6) != 0;  // SHN_UNDEF
        symbol.value = image.Load<std::uint64_t>(at + 8);
        symbol.size = image.Load<std::uint64_t>(at + 16);
    }
    return symbols;
}

// Appends the RELA entries in `table`; their places must lie in the module's memory.
Status ReadRela(const Image& image, Range table, std::uint64_t memory_end, std::size_t symbol_count,
                std::vector<Relocation>& out) {
    for (std::uint64_t at = table.begin; at < table.end; at += kRelaSize) {
        const auto info = image.Load<std::uint64_t>(at + 8);
        const Relocation relocation{
            .offset = image.Load<std::uint64_t>(at),
            .type = static_cast<std::uint32_t>(info),
            .symbol = static_cast<std::uint32_t>(info >> 32),
            .addend = image.Load<std::int64_t>(at + 16),
        };
        if (!nx::RangeFits(relocation.offset, 8, memory_end) || (info >> 32) >= symbol_count) {
            return Failf(Errc::kCorrupt, "the relocation at {:#x} is out of range", at);
        }
        out.push_back(relocation);
    }
    return {};
}

// Appends the RELR entries in `table` as R_AARCH64_RELATIVE, each addend read from its place.
Status ReadRelr(const Image& image, Range table, std::vector<Relocation>& out) {
    std::uint64_t where = 0;
    const auto add = [&](std::uint64_t place) -> Status {
        if (!image.Fits(place, 8)) {
            return Failf(Errc::kCorrupt, "a RELR relocation at {:#x} is outside the image", place);
        }
        out.push_back({.offset = place, .type = kRelocRelative, .addend = image.Load<std::int64_t>(place)});
        return {};
    };
    for (std::uint64_t at = table.begin; at < table.end; at += 8) {
        const auto entry = image.Load<std::uint64_t>(at);
        if ((entry & 1) == 0) {  // an address
            BIWA_RETURN_IF_ERROR(add(entry));
            where = entry + 8;
            continue;
        }
        for (std::uint64_t bit = 1; bit < 64; ++bit) {  // a bitmap of the next 63 places
            if (((entry >> bit) & 1) != 0) {
                BIWA_RETURN_IF_ERROR(add(where + (bit - 1) * 8));
            }
        }
        where += std::uint64_t{63} * 8;
    }
    return {};
}

Status ReadRelocations(const Image& image, const Tags& tags, std::uint64_t memory_end, Module& module) {
    if (Tag(tags, kDtRelSz) != 0) {
        return Fail(Errc::kUnsupported, "REL relocations (AArch64 modules use RELA)");
    }
    const auto rela = Table(image, tags, kDtRela, kDtRelaSz, kDtRelaEnt, kRelaSize, "RELA");
    const auto relr = Table(image, tags, kDtRelr, kDtRelrSz, kDtRelrEnt, 8, "RELR");
    const auto plt = Table(image, tags, kDtJmpRel, kDtPltRelSz, kDtNull, kRelaSize, "PLT relocation");
    if (!rela || !relr || !plt) {
        return std::unexpected(!rela ? rela.error() : !relr ? relr.error() : plt.error());
    }
    if (plt->Size() != 0 && Tag(tags, kDtPltRel) != kDtRela) {
        return Fail(Errc::kUnsupported, "PLT relocations that are not RELA");
    }
    BIWA_RETURN_IF_ERROR(ReadRela(image, *rela, memory_end, module.symbols.size(), module.relocations));
    BIWA_RETURN_IF_ERROR(ReadRelr(image, *relr, module.relocations));
    return ReadRela(image, *plt, memory_end, module.symbols.size(), module.relocations);
}

Range SegmentRange(const nx::Nso& nso, nx::NsoSegmentKind kind) {
    const nx::NsoSegment& segment = nso.segment(kind);
    return {segment.memory_offset, std::uint64_t{segment.memory_offset} + segment.size};
}

}  // namespace

Result<Module> LoadModule(nx::Nso nso) {
    if (!nso.mod0) {
        return Fail(Errc::kCorrupt, "the module has no MOD0 header");
    }
    const nx::Mod0 mod0 = *nso.mod0;
    Module module;
    module.build_id = nso.build_id;
    module.text = SegmentRange(nso, nx::NsoSegmentKind::kText);
    module.rodata = SegmentRange(nso, nx::NsoSegmentKind::kRodata);
    module.data = SegmentRange(nso, nx::NsoSegmentKind::kData);
    module.bss = {mod0.bss_start, mod0.bss_end};
    module.dynamic = mod0.dynamic;
    module.image = std::move(nso.image);
    const Image image(module.image);
    const auto tags = ReadDynamic(image, module.dynamic);
    if (!tags) {
        return std::unexpected(tags.error());
    }
    auto symbols = ReadSymbols(image, *tags);
    if (!symbols) {
        return std::unexpected(std::move(symbols).error());
    }
    module.symbols = std::move(*symbols);
    const std::uint64_t memory_end = std::max<std::uint64_t>(module.image.size(), module.bss.end);
    BIWA_RETURN_IF_ERROR(ReadRelocations(image, *tags, memory_end, module));
    return module;
}

}  // namespace biwa::lift
