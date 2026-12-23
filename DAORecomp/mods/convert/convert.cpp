#include "stdafx.h"
#include "mods/convert/convert.h"

#include <charconv>
#include <fstream>
#include <set>
#include <variant>

#include "files.h"
#include "mods/convert/gff.h"
#include "mods/convert/mesh.h"
#include "mods/convert/texture.h"
#include "mods/game_files.h"
#include "mods/mod_files.h"
#include "mods/mod_install.h"
#include "mods/mods.h"
#include "text.h"
#include "ui/erf.h"

namespace dao::mods
{
    namespace fs = std::filesystem;
    using namespace convert;

    namespace
    {
        // Bigger files aren't mod files the game could load anyway.
        constexpr uintmax_t kMaxFileBytes = 256u << 20;
        constexpr uint32_t kMaxGameFileBytes = 64u << 20;
        // All a conversion reads (unpacked): more than a mod the game could hold, so
        // a damaged or hostile archive can't keep it busy for hours.
        constexpr uint64_t kMaxReadBytes = 4ull << 30;
        // Converting stops when the drive gets this full.
        constexpr uintmax_t kMinFreeBytes = 1ull << 30;
        // Game files read for one file type's struct layouts without finding a new
        // one: then the rest are laid out as the game's own are (see Catalog::For).
        constexpr int kMaxFruitlessGameFiles = 300;
        // The longest side a mod's texture keeps. PC mods often have 2048 or 4096
        // textures, where the game's characters have 512 ones; the 360 has 512 MB for
        // everything, and a party of companions with 2048 faces (issue #17: 220 MB)
        // can run it out of memory and crash it. Bigger textures lose their largest
        // mip levels (the smaller ones are in the file). Menu atlas pages keep their
        // size: their layouts place pictures in their texels.
        constexpr uint32_t kMaxTextureSide = 1024;
        // The longest file name read from a mod's or the game's GFF files.
        constexpr size_t kMaxNameLength = 260;
        // Where conversions work (under mods/, hidden): a folder each, holding the PC
        // packages unpacked and the converted files until they're put in place.
        constexpr char kWorkFolder[] = ".converting";
        static_assert(kWorkFolder[0] == kHiddenPrefix && kOriginalsFolder[0] == kHiddenPrefix);

        // A table (.gda) and its rows' struct.
        constexpr gff::Fourcc kTableType = { 'G', '2', 'D', 'A' };
        constexpr gff::Fourcc kTableRows = { 'r', 'o', 'w', 's' };

        std::string_view Trim(std::string_view text)
        {
            while (!text.empty() && isspace(uint8_t(text.front())))
                text.remove_prefix(1);
            while (!text.empty() && isspace(uint8_t(text.back())))
                text.remove_suffix(1);
            return text;
        }

        // A manifest's text (an attribute's value or an element's), its entities and a
        // CDATA section read, control characters left out.
        std::string XmlText(std::string_view raw)
        {
            raw = Trim(raw);
            if (raw.starts_with("<![CDATA[") && raw.ends_with("]]>"))
                raw = Trim(raw.substr(9, raw.size() - 12));
            static constexpr std::pair<std::string_view, char> kEntities[] = { { "&amp;", '&' }, { "&lt;", '<' },
                { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
            std::string out;
            for (size_t i = 0; i < raw.size(); ++i)
            {
                const auto entity = std::ranges::find_if(
                    kEntities, [&](const auto& e) { return raw.substr(i).starts_with(e.first); });
                if (entity != std::end(kEntities))
                {
                    out += entity->second;
                    i += entity->first.size() - 1;
                }
                else if (uint8_t(raw[i]) >= 0x20 && raw[i] != 0x7F)
                    out += raw[i];
            }
            return out;
        }

        std::string XmlEscape(std::string_view text)
        {
            std::string out;
            for (const char c : text)
            {
                switch (c)
                {
                case '&': out += "&amp;"; break;
                case '<': out += "&lt;"; break;
                case '>': out += "&gt;"; break;
                case '"': out += "&quot;"; break;
                default: out += c;
                }
            }
            return out;
        }

        int XmlNumber(std::string_view raw, int fallback)
        {
            const std::string text = XmlText(raw);
            int value = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            return error == std::errc() && end == text.data() + text.size() ? value : fallback;
        }

        // An element's start tag ("<Name a=..."), the first in `xml`, or nothing.
        std::string_view ElementStart(std::string_view xml, std::string_view name)
        {
            for (size_t at = xml.find(fmt::format("<{}", name)); at != std::string_view::npos;
                 at = xml.find(fmt::format("<{}", name), at + 1))
            {
                const size_t after = at + 1 + name.size();
                if (after < xml.size() && (isspace(uint8_t(xml[after])) || xml[after] == '>' || xml[after] == '/'))
                    return xml.substr(at, xml.find('>', at) - at);
            }
            return {};
        }

        // What's between an element's tags, the first in `xml` (as written).
        std::string_view ElementText(std::string_view xml, std::string_view name)
        {
            const std::string_view start = ElementStart(xml, name);
            if (start.empty() || start.ends_with('/'))
                return {};
            const size_t from = size_t(start.data() - xml.data()) + start.size() + 1;
            const size_t to = xml.find(fmt::format("</{}>", name), from);
            return to == std::string_view::npos ? std::string_view() : xml.substr(from, to - from);
        }

        // Whether two paths are the same file on Windows (case aside).
        bool SamePath(const fs::path& a, const fs::path& b)
        {
            return _wcsicmp(a.c_str(), b.c_str()) == 0;
        }

        std::string FourccText(const gff::Fourcc& f)
        {
            return std::string(f.data(), 4);
        }

        std::string ExactKey(const gff::Fourcc& type, const gff::Template& tpl)
        {
            std::string key = FourccText(type) + FourccText(tpl.fourcc);
            for (const gff::FieldDef& field : tpl.fields)
                key += fmt::format(",{}", field.label);
            return key;
        }

        // The game's struct layouts per (file type, fourcc, field labels), and per
        // (file type, fourcc) for structs with optional fields. Struct-typed fields
        // name the struct by fourcc, since struct ids differ between files.
        class Catalog
        {
        public:
            void Add(std::span<const uint8_t> data)
            {
                const auto templates = gff::ReadTemplates(data);
                if (!templates || memcmp(data.data() + 8, "X360", 4) != 0)
                    return;
                gff::Fourcc type;
                memcpy(type.data(), data.data() + 12, 4);
                for (const gff::Template& tpl : *templates)
                {
                    Known known{ tpl, {} };
                    for (const gff::FieldDef& field : tpl.fields)
                        known.refs.push_back((field.flags & gff::kStruct) && field.type < templates->size()
                                ? std::optional((*templates)[field.type].fourcc)
                                : std::nullopt);
                    exact_.emplace(ExactKey(type, tpl), known);
                    any_.emplace(FourccText(type) + FourccText(tpl.fourcc), std::move(known));
                }
            }

            bool Has(const std::string& exactKey) const { return exact_.contains(exactKey); }

            // Whether For has the game's layout for a struct (not one derived).
            bool Covers(const gff::Fourcc& type, const gff::Template& src) const
            {
                if (exact_.contains(ExactKey(type, src)))
                    return true;
                const auto it = any_.find(FourccText(type) + FourccText(src.fourcc));
                return it != any_.end() && std::ranges::all_of(src.fields,
                    [&](const gff::FieldDef& f) { return it->second.tpl.Find(f.label) != nullptr; });
            }

            // The 360 layout for PC struct `src`, its struct fields renumbered to the PC file's struct ids.
            std::variant<gff::Template, std::string> For(const gff::Fourcc& type, const gff::Template& src,
                const std::vector<gff::Template>& srcTemplates) const
            {
                // A table's rows: their fields are its columns, of the table's own types,
                // so another table with as many columns says nothing of them (issues #20
                // and #26: "field 10006 has another type than the game's").
                if (type == kTableType && src.fourcc == kTableRows)
                    return Lay(src, srcTemplates, false);
                if (!Covers(type, src))
                    return Derive(src, srcTemplates);
                auto it = exact_.find(ExactKey(type, src));
                if (it == exact_.end())
                    it = any_.find(FourccText(type) + FourccText(src.fourcc));
                const Known& known = it->second;
                gff::Template out{ known.tpl.fourcc, known.tpl.size, {} };
                for (size_t i = 0; i < known.tpl.fields.size(); ++i)
                {
                    gff::FieldDef field = known.tpl.fields[i];
                    if (const gff::FieldDef* pc = src.Find(field.label))
                    {
                        const bool sameType = (pc->flags & gff::kStruct)
                            ? pc->type < srcTemplates.size() && known.refs[i] == srcTemplates[pc->type].fourcc
                            : pc->type == field.type;
                        if (!sameType || pc->flags != field.flags)
                            return fmt::format("struct {} field {} has another type than the game's",
                                FourccText(src.fourcc), field.label);
                        field.type = pc->type;
                    }
                    else if (field.flags & gff::kStruct)
                        return fmt::format("struct {} lacks field {}, which the game's has", FourccText(src.fourcc),
                            field.label);
                    out.fields.push_back(field);
                }
                return out;
            }

        private:
            struct Known
            {
                gff::Template tpl;
                std::vector<std::optional<gff::Fourcc>> refs;   // per field
            };

            // A layout for a struct the game has no example of, the way its own are
            // laid out: the widest alignment first, otherwise in the PC's order.
            static gff::Template Derive(const gff::Template& src, const std::vector<gff::Template>& templates)
            {
                return Lay(src, templates, true);
            }

            // `src`'s fields at their alignments, the widest first if `widestFirst`, else
            // in the PC's order (as the game lays out its tables' rows: in column order).
            static gff::Template Lay(const gff::Template& src, const std::vector<gff::Template>& templates,
                bool widestFirst)
            {
                auto align = [&](const gff::FieldDef& f) -> uint32_t {
                    if ((f.flags & (gff::kList | gff::kRef)) || f.type == gff::kString || f.type == gff::kTlk ||
                        f.type == gff::kGeneric)
                        return 4;
                    if (f.flags & gff::kStruct)
                        return f.type < templates.size() ? gff::StructAlign(templates[f.type], templates) : 4;
                    const uint32_t size = gff::PrimSize(f.type);
                    return size == 16 || size == 64 ? 16 : std::min(std::max(size, 1u), 8u);
                };
                // (Alignment, field), each alignment worked out once.
                std::vector<std::pair<uint32_t, gff::FieldDef>> order;
                order.reserve(src.fields.size());
                for (const gff::FieldDef& f : src.fields)
                    order.emplace_back(align(f), f);
                std::ranges::stable_sort(order, [widestFirst](const auto& a, const auto& b) {
                    if (widestFirst && a.first != b.first)
                        return a.first > b.first;
                    return a.second.offset < b.second.offset;
                });
                gff::Template out{ src.fourcc, 0, {} };
                uint32_t at = 0, most = 1;
                for (auto [a, field] : order)
                {
                    most = std::max(most, a);
                    at = (at + a - 1) / a * a;
                    field.offset = at;
                    at += gff::SlotSize(field.type, field.flags, templates);
                    out.fields.push_back(field);
                }
                out.size = (at + most - 1) / most * most;
                std::ranges::sort(out.fields, {}, &gff::FieldDef::label);
                return out;
            }

            std::unordered_map<std::string, Known> exact_;
            std::unordered_map<std::string, Known> any_;
        };

        std::vector<uint8_t> ReadHead(const fs::path& path)
        {
            return mods::ReadHead(path, kFormatHeadBytes);
        }

        // A PC archive (ui::PcErfArchive) whose files can be unpacked safely: their
        // names plain, their data inside the archive and not shared.
        class PcArchive
        {
        public:
            struct Entry
            {
                std::string name;   // UTF-8
                ui::PcErfArchive::Entry raw;
            };

            static std::variant<PcArchive, std::string> Open(const fs::path& path)
            {
                constexpr uint32_t kMaxEntries = 1u << 16;
                auto opened = ui::PcErfArchive::Open(path, kMaxEntries);
                if (auto* error = std::get_if<std::string>(&opened))
                    return std::move(*error);
                PcArchive archive(std::move(std::get<ui::PcErfArchive>(opened)));
                for (const ui::PcErfArchive::Entry& raw : archive.erf_.Entries())
                {
                    Entry entry{ WideToUtf8(raw.name), raw };
                    if (!IsPlainName(entry.name))
                        return fmt::format("a file in it has a name a file can't have ({})", entry.name);
                    if (uint64_t(raw.offset) + raw.packedSize > archive.erf_.FileSize())
                        return std::string("it's damaged");
                    archive.entries_.push_back(std::move(entry));
                }
                // Files don't share data (else a small archive could unpack to a lot).
                std::vector<std::pair<uint64_t, uint64_t>> spans;   // (offset, end)
                for (const Entry& entry : archive.entries_)
                    if (entry.raw.packedSize)
                        spans.emplace_back(entry.raw.offset, uint64_t(entry.raw.offset) + entry.raw.packedSize);
                std::ranges::sort(spans);
                for (size_t i = 1; i < spans.size(); ++i)
                    if (spans[i].first < spans[i - 1].second)
                        return std::string("it's damaged (its files overlap)");
                return archive;
            }

            const std::vector<Entry>& Entries() const { return entries_; }

            // An entry's data (unpacked); nothing if it's damaged or too big.
            std::optional<std::vector<uint8_t>> Read(const Entry& entry) const
            {
                return erf_.Read(entry.raw, kMaxFileBytes);
            }

        private:
            explicit PcArchive(ui::PcErfArchive erf) : erf_(std::move(erf)) {}

            ui::PcErfArchive erf_;
            std::vector<Entry> entries_;
        };

        // Normal maps by name, for those no material in the mod names.
        bool LooksLikeNormalMap(std::string_view stem)
        {
            for (std::string_view end : { "_n", "0n", "_nm", "_nrm", "_norm", "_normal" })
                if (stem.ends_with(end))
                    return true;
            return false;
        }

        // A menu atlas's layout (atl_<name>_dat.xml): the pages (atl_<name>_00.dds, ...)
        // and where on them each of the menus' pictures is.
        bool IsAtlasLayout(std::string_view name)
        {
            return name.starts_with("atl_") && name.ends_with("_dat.xml");
        }

        // An atlas layout's places, without the pictures' names (which differ between
        // the versions): each one's page, place on it (in texels of a 4096 page, so
        // however it's written) and size.
        std::set<std::string> AtlasPlaces(std::string_view xml)
        {
            std::set<std::string> places;
            std::string page;
            // (Each element from its '<' to its '>', the next looked for after that.)
            size_t close = 0;
            for (size_t at = xml.find('<'); at != std::string_view::npos && (close = xml.find('>', at)) != std::string_view::npos;
                 at = xml.find('<', close))
            {
                const std::string_view element = xml.substr(at, close - at);
                if (element.starts_with("<AtlasTexture"))
                    page = Lower(XmlAttribute(element, "Name"));
                else if (element.starts_with("<SourceTexture"))
                {
                    const std::string place(XmlAttribute(element, "OffsetAndScale"));
                    float v[4];
                    if (sscanf(place.c_str(), "%f %f %f %f", &v[0], &v[1], &v[2], &v[3]) != 4)
                        continue;
                    places.insert(fmt::format("{} {} {} {} {} {}", page, lround(v[0] * 4096), lround(v[1] * 4096),
                        lround(v[2] * 4096), lround(v[3] * 4096), XmlAttribute(element, "OriginalImageSize")));
                }
            }
            return places;
        }

        // The textures a material (.mao, XML) uses as normal maps: their names, lower
        // case, without the extension.
        void FindNormalMaps(std::string_view mao, std::set<std::string>& out)
        {
            size_t close = 0;
            for (size_t at = mao.find("<Texture"); at != std::string_view::npos && (close = mao.find('>', at)) != std::string_view::npos;
                 at = mao.find("<Texture", close))
            {
                const std::string_view element = mao.substr(at, close - at);
                if (Lower(XmlAttribute(element, "Name")).find("normal") == std::string::npos)
                    continue;
                const std::string texture = Lower(XmlAttribute(element, "ResName"));
                out.insert(texture.substr(0, texture.rfind('.')));
            }
        }

        enum class Kind
        {
            Texture,   // a .dds, converted to .xds
            Other,     // converted if it's a PC GFF file, else copied as it is
            BodyModel, // a body mesh's PC model, which the mod lacks, made from the game's (AddBodyModels)
        };

        struct Job
        {
            Kind kind;
            fs::path source;      // the file, or the archive it's in
            int archive = -1;     // the archive's index, if it's in one
            size_t entry = 0;
            std::string label;    // where it is in the mod, for messages
            fs::path target;      // the 360 file
            TextureOptions texture;
            bool distant = false;   // a copy for distant models
            fs::path temp;          // converted, in the work folder
            std::string mesh;       // a BodyModel's mesh file name (lower case)
        };

        // Animation curves (CURV, in dialogs' and cutscenes' animations): the PC's have
        // their keyframes in a list of VERT structs (time, value) and the tangents
        // between them in a list of TRAN structs; the 360's have one float list: 0,
        // then each keyframe's time and value. (All 13,853 PC curves of a dialog mod,
        // and the 360's of the same dialogs, have straight tangents: TRAN type 1 and
        // no control points. The 0 is taken to mean that; other tangents become it.)
        constexpr gff::Fourcc kCurve = { 'C', 'U', 'R', 'V' };
        constexpr uint32_t kCurveKeys = 5351, kCurveTangents = 5352, kCurveFloats = 5354;
        constexpr uint32_t kKeyTime = 5370, kKeyValue = 5371, kTangentType = 5380;
        constexpr uint8_t kStraightTangent = 1;

        // Gives PC curve templates the 360's fields; their struct ids.
        std::set<uint32_t> ConvertCurveTemplates(std::vector<gff::Template>& templates)
        {
            std::set<uint32_t> curves;
            for (uint32_t sid = 0; sid < templates.size(); ++sid)
            {
                gff::Template& tpl = templates[sid];
                if (tpl.fourcc != kCurve || !tpl.Find(kCurveKeys) || tpl.Find(kCurveFloats))
                    continue;
                std::erase_if(tpl.fields,
                    [](const gff::FieldDef& f) { return f.label == kCurveKeys || f.label == kCurveTangents; });
                tpl.fields.push_back({ kCurveFloats, gff::kF32, gff::kList, 0 });
                std::ranges::sort(tpl.fields, {}, &gff::FieldDef::label);
                curves.insert(sid);
            }
            return curves;
        }

        // Converts the file's PC curves to the 360's form; the number whose tangents
        // weren't straight (and became so).
        size_t ConvertCurves(gff::File& file)
        {
            const std::set<uint32_t> curves = ConvertCurveTemplates(file.templates);
            if (curves.empty())
                return 0;
            auto f32 = [](float value) {
                gff::Value v;
                v.kind = gff::Value::Kind::Prim;
                v.type = gff::kF32;
                v.bytes.resize(sizeof(value));
                memcpy(v.bytes.data(), &value, sizeof(value));   // little-endian, as Read gives them
                return v;
            };
            size_t bent = 0;
            std::vector<gff::Value*> stack = { &file.root };
            while (!stack.empty())
            {
                gff::Value& v = *stack.back();
                stack.pop_back();
                for (gff::Value& item : v.items)
                    stack.push_back(&item);
                for (gff::Field& field : v.fields)
                    stack.push_back(&field.value);
                if (v.kind != gff::Value::Kind::Struct || !curves.contains(v.sid))
                    continue;
                gff::Value floats;
                if (const gff::Value* keys = v.Find(kCurveKeys); keys && keys->kind == gff::Value::Kind::List)
                {
                    floats.kind = gff::Value::Kind::List;
                    floats.type = gff::kF32;
                    floats.items.push_back(f32(0.0f));
                    for (const gff::Value& key : keys->items)
                    {
                        for (const uint32_t label : { kKeyTime, kKeyValue })
                        {
                            const gff::Value* part = key.Find(label);
                            floats.items.push_back(part && part->kind == gff::Value::Kind::Prim &&
                                    part->bytes.size() == sizeof(float)
                                ? *part
                                : f32(0.0f));
                        }
                    }
                }
                if (const gff::Value* tangents = v.Find(kCurveTangents))
                {
                    const bool straight = std::ranges::all_of(tangents->items, [](const gff::Value& tangent) {
                        const gff::Value* type = tangent.Find(kTangentType);
                        return type && type->kind == gff::Value::Kind::Prim && type->bytes.size() == 1 &&
                            type->bytes[0] == kStraightTangent;
                    });
                    bent += !straight;
                }
                std::erase_if(v.fields,
                    [](const gff::Field& f) { return f.label == kCurveKeys || f.label == kCurveTangents; });
                v.fields.push_back({ kCurveFloats, std::move(floats) });
            }
            return bent;
        }

        // Face morphs (.mor): for each part of the head (FaceM1, EyesM1, ...), the shape as
        // every vertex's position, in the order of the head mesh's vertices. The 360's head
        // meshes have more vertices than the PC's, in another order (Alistair's face: 2,374
        // and 2,282), so a PC morph's positions fit no 360 mesh: the game shows the plain
        // head without its face (issue #17).
        constexpr gff::Fourcc kMorph = { 'M', 'O', 'R', 'P' };
        // GFF labels: the morph's head models (names, no extension), its parts, and each
        // part's name, vertex count and positions.
        constexpr uint32_t kMorphModels = 23000, kMorphParts = 23002;
        constexpr uint32_t kMorphName = 2, kMorphVertexCount = 8013, kMorphVertices = 8024;
        // Positions closer than this are the same (the PC's and the 360's are the same
        // numbers where the shape is the same).
        constexpr float kSameShapeMeters = 0.0005f;

        // A name from a GFF file (UTF-16), lowercase UTF-8.
        std::string LowerName(std::u16string_view name)
        {
            return Lower(WideToUtf8(std::wstring(name.begin(), name.end())));
        }

        struct MorphFix
        {
            size_t parts = 0;      // parts given the game's vertices
            size_t reshaped = 0;   // of those, parts the mod had given another shape
        };

        // A part's positions: each vertex is four floats (x, y, z, w), of which x, y, z.
        // Leaves out any that aren't finite or are far beyond a head's size (SameShape's
        // grid cells must fit).
        std::vector<std::array<float, 3>> MorphPositions(const gff::Value& part)
        {
            std::vector<std::array<float, 3>> out;
            const auto* list = part.Find(kMorphVertices);
            if (!list)
                return out;
            for (size_t i = 0; i + 3 < list->items.size(); i += 4)
            {
                std::array<float, 3> p;
                bool usable = true;
                for (size_t c = 0; c < 3; ++c)
                {
                    const auto& bytes = list->items[i + c].bytes;
                    float v = 0;
                    if (bytes.size() == sizeof(v))
                        memcpy(&v, bytes.data(), sizeof(v));
                    usable = usable && std::isfinite(v) && std::fabs(v) < 1e6f;
                    p[c] = v;
                }
                if (usable)
                    out.push_back(p);
            }
            return out;
        }

        // Whether every position of `game` has one of `mod` at it (the same shape,
        // whatever the vertices' order and count).
        bool SameShape(const std::vector<std::array<float, 3>>& mod, const std::vector<std::array<float, 3>>& game)
        {
            const auto cell = [](const std::array<float, 3>& p, int dx, int dy, int dz) {
                return std::array<int64_t, 3>{ int64_t(std::floor(p[0] / kSameShapeMeters)) + dx,
                    int64_t(std::floor(p[1] / kSameShapeMeters)) + dy, int64_t(std::floor(p[2] / kSameShapeMeters)) + dz };
            };
            std::map<std::array<int64_t, 3>, std::vector<size_t>> grid;
            for (size_t i = 0; i < mod.size(); ++i)
                grid[cell(mod[i], 0, 0, 0)].push_back(i);
            for (const auto& p : game)
            {
                bool found = false;
                for (int dx = -1; dx <= 1 && !found; ++dx)
                    for (int dy = -1; dy <= 1 && !found; ++dy)
                        for (int dz = -1; dz <= 1 && !found; ++dz)
                        {
                            const auto bucket = grid.find(cell(p, dx, dy, dz));
                            if (bucket == grid.end())
                                continue;
                            for (size_t i : bucket->second)
                            {
                                const float ex = mod[i][0] - p[0], ey = mod[i][1] - p[1], ez = mod[i][2] - p[2];
                                if (ex * ex + ey * ey + ez * ez <= kSameShapeMeters * kSameShapeMeters)
                                {
                                    found = true;
                                    break;
                                }
                            }
                        }
                if (!found)
                    return false;
            }
            return true;
        }

        // A PC morph replacing one of the game's: each part whose vertex count isn't the
        // game's part's takes the game's positions (in the 360 mesh's order); the rest of
        // the morph (its head, hair and eye models, textures and tints) stays the mod's.
        MorphFix UseGameMorphVertices(gff::File& morph, const gff::File& gameMorph)
        {
            MorphFix fix;
            auto* parts = morph.root.Find(kMorphParts);
            const auto* gameParts = gameMorph.root.Find(kMorphParts);
            if (!parts || !gameParts)
                return fix;
            for (auto& part : parts->items)
            {
                const auto* count = part.Find(kMorphVertexCount);
                if (part.kind != gff::Value::Kind::Struct || !count || !count->U32())
                    continue;
                const auto name = part.Find(kMorphName);
                const auto game = std::ranges::find_if(gameParts->items, [&](const gff::Value& other) {
                    const auto* otherName = other.Find(kMorphName);
                    return name && otherName && otherName->text == name->text && other.Find(kMorphVertices) &&
                        other.Find(kMorphVertexCount);
                });
                if (game == gameParts->items.end() || game->Find(kMorphVertexCount)->U32() == count->U32())
                    continue;
                if (!SameShape(MorphPositions(part), MorphPositions(*game)))
                    ++fix.reshaped;
                part.At(kMorphVertexCount) = *game->Find(kMorphVertexCount);
                part.At(kMorphVertices) = *game->Find(kMorphVertices);
                ++fix.parts;
            }
            return fix;
        }

        std::variant<std::vector<uint8_t>, std::string> ConvertGff(std::span<const uint8_t> data,
            const Catalog& catalog, const std::string& label, const gff::File* gameModel, bool distant,
            const gff::File* meshModel, const gff::File* gameMorph, MorphFix* morphFix)
        {
            try
            {
                auto file = gff::Read(data);
                if (!file)
                    return std::string("it isn't a well-formed GFF file");
                if (const size_t bent = ConvertCurves(*file))
                    LOGW("Convert: {}: {} animation curves had tangents other than straight ones, which they now have",
                        label, bent);
                if (file->type == gff::Fourcc{ 'M', 'E', 'S', 'H' })
                    if (auto error = ConvertMesh(*file))
                        return *error;
                if (gameModel)
                    if (auto error = ConvertSkeleton(*file, *gameModel, distant))
                        return *error;
                if (meshModel)
                    if (auto error = UseGameMeshPalettes(*file, *meshModel))
                        return *error;
                if (gameMorph && morphFix && file->type == kMorph)
                    *morphFix = UseGameMorphVertices(*file, *gameMorph);
                std::vector<gff::Template> templates;
                for (const gff::Template& tpl : file->templates)
                {
                    auto layout = catalog.For(file->type, tpl, file->templates);
                    if (auto* error = std::get_if<std::string>(&layout))
                        return *error;
                    templates.push_back(std::move(std::get<gff::Template>(layout)));
                }
                return gff::WriteX360(*file, templates);
            }
            catch (const std::bad_alloc&)
            {
                return std::string("it's too big to convert");
            }
            catch (const std::exception& error)
            {
                return std::string(error.what());
            }
        }

        bool WriteAll(const fs::path& path, std::span<const uint8_t> data)
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            return file.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size())) && file.flush();
        }

        // mods/.originals/<mod> (converting a mod again adds to it).
        fs::path OriginalsFolder(const fs::path& modFolder)
        {
            return modFolder.parent_path() / kOriginalsFolder / modFolder.filename();
        }

        std::string Relative(const fs::path& path, const fs::path& base)
        {
            return WideToUtf8(path.lexically_relative(base).generic_wstring());
        }

        // One mod's conversion: what to convert (jobs), the PC files to set aside,
        // and the outcome.
        class Conversion
        {
        public:
            Conversion(const fs::path& modFolder, const fs::path& gameRoot, const GameFiles& game,
                std::stop_token stop, ConvertResult& result)
                : mod_(modFolder), gameRoot_(gameRoot), game_(game), stop_(stop), result_(result),
                  work_(modFolder.parent_path() / kWorkFolder /
                      (modFolder.filename().native() + L"-" + std::to_wstring(GetCurrentProcessId())))
            {
            }

            void Run()
            {
                Gather();
                if (!result_.problems.empty() || Stopped())
                    return;
                FixAtlases();
                if (Stopped())
                    return;
                if (jobs_.empty() && aside_.empty())
                {
                    result_.problems.push_back("It has no files in the PC version's formats.");
                    return;
                }
                AddBodyModels();
                if (Stopped())
                    return;
                MarkNormalMaps();
                CapTextureSizes();
                AddDistantCopies();
                FindMeshModels();
                if (Stopped() || !CheckSkeletons() || !ConvertAll())
                {
                    result_.notes.clear();   // They describe a conversion that didn't happen.
                    return;
                }
                PutInPlace();
                if (result_.converted && manifest_)
                    DescribeFromManifest(mod_, *manifest_);
            }

        private:
            // Whether to stop (said once).
            bool Stopped()
            {
                if (stop_.stop_requested() && !stopped_)
                {
                    stopped_ = true;
                    result_.problems.push_back("Stopped.");
                }
                return stopped_;
            }

            void Gather()
            {
                std::vector<fs::path> files;
                std::error_code ec;
                for (auto it = fs::recursive_directory_iterator(mod_, ec);
                     !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                {
                    if (std::error_code fileEc; it->is_regular_file(fileEc))
                        files.push_back(it->path());
                }
                if (ec)
                {
                    result_.problems.push_back(fmt::format("Can't list the mod's files: {}", ec.message()));
                    return;
                }
                // A PC package added as a mod keeps its manifest at the top; a mod converted
                // before has its add-ins' manifest (whose add-ins stay listed if their
                // folders are still there: see AddAddinsManifest).
                for (const fs::path& path : files)
                {
                    const fs::path relative = path.lexically_relative(mod_);
                    if (path.parent_path() == mod_ && Lower(Utf8(path.filename())) == "manifest.xml")
                    {
                        ReadAddins(path);
                        if (!manifest_)
                            manifest_ = path;
                    }
                    else if (SamePath(relative, fs::path(kAddinsFolder) / kAddinsManifest))
                    {
                        ReadAddins(path);
                        addinsManifest_ = path;
                    }
                }
                // Loose files first, so they win over archives' and packages' of the same name.
                std::vector<fs::path> archives, packages;
                std::vector<std::pair<fs::path, fs::path>> addinArchives;   // (archive, into)
                for (const fs::path& path : files)
                {
                    if (Stopped())
                        return;
                    const fs::path relative = path.lexically_relative(mod_);
                    const std::string extension = Lower(Utf8(path.extension()));
                    // (Only those that may be PC files are read.)
                    const auto head = extension == ".xds" || IsDocument(path) ? std::vector<uint8_t>() : ReadHead(path);
                    if (const auto target = AddinTarget(relative))
                    {
                        // An add-in's file, which goes to its place in addins/ (if not there yet).
                        if (IsPcArchive(head))
                        {
                            aside_.push_back(path);
                            addinArchives.emplace_back(path, target->parent_path());
                        }
                        else if (!SamePath(*target, path) || IsPcGff(head) || extension == ".dds")
                        {
                            aside_.push_back(path);
                            AddAddinFile(path, -1, 0, Relative(path, mod_), *target);
                        }
                    }
                    else if (IsInAddinModule(relative))
                    {
                        // An installed package's module: of no use here.
                        LeaveOutModuleFile(path);
                        aside_.push_back(path);
                    }
                    else if (extension == ".dazip")
                        packages.push_back(path);
                    else if (IsPcArchive(head))
                        archives.push_back(path);
                    else if (extension == ".dds")
                    {
                        fs::path target = path;
                        target.replace_extension(".xds");
                        aside_.push_back(path);
                        // A mod with both keeps its own .xds.
                        if (!fs::exists(target, ec))
                            AddJob({ Kind::Texture, path, -1, 0, Relative(path, mod_), target });
                    }
                    else if (IsPcGff(head))
                    {
                        aside_.push_back(path);
                        AddJob({ Kind::Other, path, -1, 0, Relative(path, mod_), path });
                    }
                    else if (extension == ".mao")
                        materials_.push_back(path);
                    else if (IsAtlasLayout(Lower(Utf8(path.filename()))))
                        atlases_.push_back(path);
                }
                for (const fs::path& path : archives)
                {
                    aside_.push_back(path);
                    // In override/, its files go next to it; elsewhere, into override/<its name>/.
                    const fs::path into = IsUnder(path.lexically_relative(mod_).parent_path(), "override")
                        ? path.parent_path()
                        : mod_ / "packages" / "core" / "override" / path.stem();
                    AddArchive(path, into, Relative(path, mod_));
                }
                for (const auto& [path, into] : addinArchives)
                    AddAddinArchive(path, into, Relative(path, mod_));
                for (const fs::path& path : packages)
                {
                    if (Stopped())
                        return;
                    aside_.push_back(path);
                    const fs::path into = IsUnder(path.lexically_relative(mod_).parent_path(), "override")
                        ? path.parent_path() / path.stem()
                        : mod_ / "packages" / "core" / "override" / path.stem();
                    AddPackage(path, into);
                }
                if (!usedAddins_.empty())
                    AddAddinsManifest();
                if (moduleContent_)
                    result_.notes.push_back("Its add-in module (new areas or a campaign) was left out: the Xbox 360 "
                                            "version loads only add-ins that extend a campaign, so only its other "
                                            "files are used.");
                else if (moduleText_)
                    result_.notes.push_back("Its add-in's talk table was left out (the add-in's name and description "
                                            "for the PC version's list of add-ins): only add-ins can use one.");
            }

            // Whether the job was added (not left out for another making its file).
            bool AddJob(Job job)
            {
                const std::string key = Lower(Utf8(job.target));
                if (const auto it = targets_.find(key); it != targets_.end())
                {
                    result_.notes.push_back(fmt::format("{} and {} both make {}: kept the first.",
                        jobs_[it->second].label, job.label, Relative(job.target, mod_)));
                    return false;
                }
                std::error_code ec;
                // A file already there that this doesn't replace (one set aside is replaced).
                if (!SamePath(job.target, job.source) && fs::exists(job.target, ec) &&
                    std::ranges::none_of(aside_, [&](const fs::path& p) { return SamePath(p, job.target); }))
                {
                    result_.notes.push_back(fmt::format("Kept the mod's own {} (not the one from {}).",
                        Relative(job.target, mod_), job.label));
                    return false;
                }
                targets_.emplace(key, jobs_.size());
                jobs_.push_back(std::move(job));
                return true;
            }

            // The add-ins in a PC manifest that extend a campaign (the others are left out).
            void ReadAddins(const fs::path& manifestXml)
            {
                constexpr uintmax_t kMaxManifestBytes = 1 << 20;
                const auto bytes = ReadAll(manifestXml, kMaxManifestBytes);
                if (!bytes)
                    return;
                // UTF-16 (with its BOM), UTF-8, or else the Western Windows code page (as
                // mod_install reads manifests): the manifest written is UTF-8.
                std::string xml(bytes->begin(), bytes->end());
                if (xml.starts_with("\xFF\xFE"))
                {
                    std::wstring wide((xml.size() - 2) / 2, L'\0');
                    memcpy(wide.data(), xml.data() + 2, wide.size() * sizeof(wchar_t));
                    xml = WideToUtf8(wide);
                }
                else if (xml.starts_with("\xEF\xBB\xBF"))
                    xml.erase(0, 3);
                else if (!IsUtf8(xml))
                    xml = WideToUtf8(ToWide(xml, 1252));
                // A real package has one add-in or a few; a manifest's text is short. More
                // isn't one (and mustn't make the generated manifest huge).
                constexpr size_t kMaxAddins = 64, kMaxItems = 1024, kMaxText = 4096;
                auto text = [&](std::string_view raw) { return Truncate(XmlText(raw), kMaxText); };
                size_t items = 0;
                for (size_t at = xml.find("<AddInItem"); at != std::string::npos && items++ < kMaxItems &&
                     addins_.size() < kMaxAddins && !Stopped();
                     at = xml.find("<AddInItem", at + 1))
                {
                    // To its end tag, or the next item's start if that comes first.
                    const size_t end = std::min({ xml.find("</AddInItem>", at), xml.find("<AddInItem", at + 1), xml.size() });
                    std::string_view item = std::string_view(xml).substr(at, end - at);
                    const std::string_view element = item.substr(0, item.find('>'));
                    if (element.ends_with('/'))
                        item = element;   // <AddInItem ... />: nothing inside
                    Addin addin;
                    addin.uid = XmlText(XmlAttribute(element, "UID"));
                    addin.extends = text(XmlAttribute(element, "ExtendedModuleUID"));
                    addin.name = text(XmlAttribute(element, "Name"));
                    addin.priority = XmlNumber(XmlAttribute(element, "Priority"), 100);
                    addin.type = XmlNumber(ElementText(item, "Type"), 1);
                    addin.title = text(XmlAttribute(ElementStart(item, "Title"), "DefaultText"));
                    addin.description = text(XmlAttribute(ElementStart(item, "Description"), "DefaultText"));
                    if (addin.title.empty())
                        addin.title = addin.name.empty() ? addin.uid : addin.name;
                    // (Its UID names its folder.)
                    if (!addin.extends.empty() && IsPlainName(addin.uid) && addin.uid.size() <= kMaxNameLength)
                        addins_.try_emplace(Lower(addin.uid), std::move(addin));
                }
            }

            // Where a file of a mod or package (its relative path) goes if it's one of an
            // add-in in addins_ (addins/<UID>/core/ or module/): the same place in the mod's
            // addins/<UID>/, but what was in data/ (archives) goes into override/, which the
            // game reads loose files from.
            std::optional<fs::path> AddinTarget(const fs::path& relative) const
            {
                const std::vector<fs::path> parts(relative.begin(), relative.end());
                for (size_t i = 0; i + 3 < parts.size(); ++i)
                {
                    if (Lower(Utf8(parts[i])) != kAddinsFolder)
                        continue;
                    const auto addin = addins_.find(Lower(Utf8(parts[i + 1])));
                    const std::string part = Lower(Utf8(parts[i + 2]));
                    if (addin == addins_.end() || (part != "core" && part != "module"))
                        continue;
                    fs::path target = mod_ / kAddinsFolder / FromUtf8(addin->second.uid) / part;
                    size_t rest = i + 3;
                    if (Lower(Utf8(parts[rest])) == "data" && rest + 1 < parts.size())
                    {
                        target /= "override";
                        ++rest;
                    }
                    for (; rest < parts.size(); ++rest)
                        target /= parts[rest];
                    return target;
                }
                return std::nullopt;
            }

            void AddAddinFile(const fs::path& source, int archive, size_t entry, std::string label, fs::path target)
            {
                const bool texture = Lower(Utf8(target.extension())) == ".dds";
                if (texture)
                    target.replace_extension(".xds");
                if (AddJob({ texture ? Kind::Texture : Kind::Other, source, archive, entry, std::move(label), target }))
                    usedAddins_.insert(AddinOf(target));
            }

            // An add-in's archive, unpacked into `into` (in its folder in addins/).
            void AddAddinArchive(const fs::path& path, const fs::path& into, const std::string& label)
            {
                if (AddArchive(path, into, label) > 0)
                    usedAddins_.insert(AddinOf(into));
            }

            // The add-in (lower-case UID) a path in the mod's addins/<UID>/ is in.
            std::string AddinOf(const fs::path& path) const
            {
                const fs::path relative = path.lexically_relative(mod_);
                auto it = relative.begin();
                return it != relative.end() && ++it != relative.end() ? Lower(Utf8(*it)) : std::string();
            }

            // Writes addins/manifest.xml: the add-ins in the 360 version's manifest format,
            // which is the PC's with a LicenseMask (the game loads an add-in only if its
            // DLC licence covers it: the mod's has all, see kernel/xam.cpp).
            void AddAddinsManifest()
            {
                std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Manifest>\n\t<AddInsList>\n";
                for (const auto& [key, addin] : addins_)
                {
                    // Those whose files this converts, or converted before (their folder's there).
                    std::error_code ec;
                    if (!usedAddins_.contains(key) &&
                        !fs::is_directory(mod_ / kAddinsFolder / FromUtf8(addin.uid), ec))
                        continue;
                    xml += fmt::format("\t\t<AddInItem UID=\"{}\" Name=\"{}\" ExtendedModuleUID=\"{}\" "
                                       "Priority=\"{}\" LicenseMask=\"1\">\n",
                        XmlEscape(addin.uid), XmlEscape(addin.name), XmlEscape(addin.extends), addin.priority);
                    xml += fmt::format("\t\t\t<Title DefaultText=\"{0}\"><en-us>{0}</en-us></Title>\n",
                        XmlEscape(addin.title));
                    xml += fmt::format("\t\t\t<Description DefaultText=\"{0}\"><en-us>{0}</en-us></Description>\n",
                        XmlEscape(addin.description));
                    xml += fmt::format("\t\t\t<Type>{}</Type>\n\t\t</AddInItem>\n", addin.type);
                    result_.notes.push_back(fmt::format("Its add-in \"{}\" (extending \"{}\") is loaded as "
                                                        "downloadable content is.",
                        addin.title, addin.extends));
                }
                xml += "\t</AddInsList>\n</Manifest>\n";
                const fs::path file = work_.Dir() / L"addins-manifest.xml";
                if (!WriteFileAtomically(file, xml))
                {
                    result_.leftOut.push_back(fmt::format("{}/{}: can't be written", kAddinsFolder, kAddinsManifest));
                    return;
                }
                // One from converting before is replaced (and kept in originals).
                if (addinsManifest_)
                    aside_.push_back(*addinsManifest_);
                AddJob({ Kind::Other, file, -1, 0, "the add-ins' manifest",
                    addinsManifest_.value_or(mod_ / kAddinsFolder / kAddinsManifest) });
            }

            // How many of its files are added.
            size_t AddArchive(const fs::path& path, const fs::path& into, const std::string& label)
            {
                auto opened = PcArchive::Open(path);
                if (auto* error = std::get_if<std::string>(&opened))
                {
                    result_.leftOut.push_back(fmt::format("{}: {}", label, *error));
                    return 0;
                }
                size_t added = 0;
                archives_.push_back(std::move(std::get<PcArchive>(opened)));
                const int index = int(archives_.size() - 1);
                const auto& entries = archives_.back().Entries();
                for (size_t i = 0; i < entries.size(); ++i)
                {
                    fs::path target = into / FromUtf8(entries[i].name);
                    const bool texture = Lower(Utf8(target.extension())) == ".dds";
                    if (texture)
                        target.replace_extension(".xds");
                    added += AddJob({ texture ? Kind::Texture : Kind::Other, path, index, i,
                        label + "/" + entries[i].name, target });
                }
                return added;
            }

            // A file of an add-in's module, which is left out: whether it's only text
            // (talk tables, or an archive of them) or more.
            void LeaveOutModuleFile(const fs::path& path)
            {
                bool text = Lower(Utf8(path.extension())) == ".tlk";
                if (!text && IsPcArchive(ReadHead(path)))
                {
                    auto opened = PcArchive::Open(path);
                    if (const auto* archive = std::get_if<PcArchive>(&opened))
                        text = std::ranges::all_of(archive->Entries(),
                            [](const auto& entry) { return Lower(entry.name).ends_with(".tlk"); });
                }
                (text ? moduleText_ : moduleContent_) = true;
            }

            // Unpacks a .dazip and adds its files (but its add-in modules).
            void AddPackage(const fs::path& path, const fs::path& into)
            {
                const std::string label = Relative(path, mod_);
                const fs::path unpacked = work_.Dir() / L"packages" / std::to_wstring(++unpacked_);
                std::error_code ec;
                fs::create_directories(unpacked, ec);
                std::string error;
                if (ec || !UnpackArchive(path, unpacked, stop_, error))
                {
                    result_.leftOut.push_back(fmt::format("{}: {}", label, ec ? ec.message() : error));
                    return;
                }
                // Its files are in Contents/; Manifest.xml beside it describes it (the
                // first package's describes the mod).
                const fs::path contents = unpacked / "Contents";
                if (fs::is_regular_file(unpacked / "Manifest.xml", ec))
                {
                    ReadAddins(unpacked / "Manifest.xml");
                    if (!manifest_)
                        manifest_ = unpacked / "Manifest.xml";
                }
                std::vector<fs::path> archives;
                std::vector<std::pair<fs::path, fs::path>> addinArchives;   // (archive, into)
                for (auto it = fs::recursive_directory_iterator(contents, ec);
                     !ec && it != fs::recursive_directory_iterator() && !Stopped(); it.increment(ec))
                {
                    if (std::error_code fileEc; !it->is_regular_file(fileEc))
                        continue;
                    const fs::path relative = it->path().lexically_relative(contents);
                    const std::string entryLabel = label + "/" + WideToUtf8(relative.generic_wstring());
                    if (const auto target = AddinTarget(relative))
                    {
                        if (IsPcArchive(ReadHead(it->path())))
                            addinArchives.emplace_back(it->path(), target->parent_path());
                        else
                            AddAddinFile(it->path(), -1, 0, entryLabel, *target);
                        continue;
                    }
                    if (IsInAddinModule(relative))
                    {
                        LeaveOutModuleFile(it->path());
                        continue;
                    }
                    fs::path target = into / relative;
                    if (IsPcArchive(ReadHead(it->path())))
                        archives.push_back(it->path());
                    else if (Lower(Utf8(target.extension())) == ".dds")
                    {
                        target.replace_extension(".xds");
                        AddJob({ Kind::Texture, it->path(), -1, 0, entryLabel, target });
                    }
                    else
                        AddJob({ Kind::Other, it->path(), -1, 0, entryLabel, target });
                }
                for (const fs::path& archive : archives)
                {
                    const fs::path relative = archive.lexically_relative(contents);
                    AddArchive(archive, (into / relative).parent_path(),
                        label + "/" + WideToUtf8(relative.generic_wstring()));
                }
                for (const auto& [archive, addinInto] : addinArchives)
                    AddAddinArchive(archive, addinInto,
                        label + "/" + WideToUtf8(archive.lexically_relative(contents).generic_wstring()));
            }

            // What's read counts toward kMaxReadBytes; past it, nothing more is.
            std::optional<std::vector<uint8_t>> Counted(std::optional<std::vector<uint8_t>> data)
            {
                if (data && (readBytes_ += data->size()) > kMaxReadBytes)
                {
                    tooMuch_ = true;
                    return std::nullopt;
                }
                return data;
            }

            // A job's file (unpacked).
            std::optional<std::vector<uint8_t>> Load(const Job& job)
            {
                if (tooMuch_)
                    return std::nullopt;
                return Counted(job.archive >= 0
                        ? archives_[job.archive].Read(archives_[job.archive].Entries()[job.entry])
                        : ReadAll(job.source, kMaxFileBytes));
            }

            // Enough of a job's PC GFF file for its struct templates: a loose file's
            // are before its data, so the rest isn't read.
            std::optional<std::vector<uint8_t>> LoadTemplates(const Job& job)
            {
                constexpr size_t kGffHeaderBytes = 28, kDataOffsetAt = 24;
                if (job.archive >= 0)
                    return Load(job);
                const auto header = mods::ReadHead(job.source, kGffHeaderBytes);
                std::error_code ec;
                const uintmax_t size = fs::file_size(job.source, ec);
                if (header.size() < kGffHeaderBytes || !IsPcGff(header) || ec || tooMuch_)
                    return std::nullopt;
                const uintmax_t templatesEnd = std::min<uintmax_t>(ui::ReadLE32(header, kDataOffsetAt), size);
                return Counted(mods::ReadHead(job.source, size_t(std::min<uintmax_t>(templatesEnd, kMaxFileBytes))));
            }

            // The game's model whose bone numbers a job's .mmh takes: the one it replaces, or
            // the one BorrowRig chose. Nothing if there's none (or error, if it can't be read).
            std::optional<gff::File> GameModel(const Job& job, std::optional<std::string>& error)
            {
                const auto borrowed = borrowedRigs_.find(job.target);
                const std::string name = borrowed != borrowedRigs_.end() ? borrowed->second : Lower(Utf8(job.target.filename()));
                if (!game_.Has(name))
                    return std::nullopt;
                const auto original = game_.ReadFile(name, kMaxGameFileBytes);
                auto model = original ? gff::Read(*original) : std::nullopt;
                if (!model || !model->IsX360())
                {
                    error = "the game's copy of this model can't be read; check the game's files";
                    return std::nullopt;
                }
                return model;
            }

            // The game's model of the game mesh a job's .mmh draws (see FindMeshModels), or
            // nothing (or error, if it can't be read).
            std::optional<gff::File> MeshModel(const Job& job, std::optional<std::string>& error)
            {
                const auto found = meshModels_.find(job.target);
                if (found == meshModels_.end())
                    return std::nullopt;
                const auto original = game_.ReadFile(found->second, kMaxGameFileBytes);
                auto model = original ? gff::Read(*original) : std::nullopt;
                if (!model || !model->IsX360())
                {
                    error = "the game's model of its mesh can't be read; check the game's files";
                    return std::nullopt;
                }
                return model;
            }

            // The mod's own models (not the distant copies made here) drawing one of the
            // game's meshes, which the mod doesn't have: the game's model of that mesh, named
            // as the game names them (hm_uhm_bas_0.msh: hm_uhm_basa_0.mmh), checked to draw it.
            void FindMeshModels()
            {
                const auto readBefore = readBytes_;
                std::set<std::string> names;   // the mod's files
                for (const Job& job : jobs_)
                    names.insert(Lower(Utf8(job.target.filename())));
                std::error_code ec;
                for (auto it = fs::recursive_directory_iterator(mod_, ec);
                     !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                {
                    if (std::error_code fileEc; it->is_regular_file(fileEc))
                        names.insert(Lower(Utf8(it->path().filename())));
                }
                for (const Job& job : jobs_)
                {
                    if (Stopped())
                        break;
                    if (job.distant || job.kind == Kind::BodyModel || Lower(Utf8(job.target.extension())) != ".mmh")
                        continue;
                    const auto data = Load(job);
                    const auto model = data && IsPcGff(*data) ? gff::Read(*data) : std::nullopt;
                    if (!model || !HasSkeleton(*model))
                        continue;
                    const std::u16string meshName = ModelMeshName(*model);
                    if (meshName.empty() || meshName.size() > kMaxNameLength)
                        continue;
                    const std::string mesh = LowerName(meshName);
                    // name_<level>.msh -> namea_<level>.mmh
                    const size_t level = mesh.rfind('_');
                    if (names.contains(mesh) || !game_.Has(mesh) || !mesh.ends_with(".msh") || level == std::string::npos)
                        continue;
                    const std::string candidate = mesh.substr(0, level) + "a" +
                        mesh.substr(level, mesh.size() - level - strlen(".msh")) + ".mmh";
                    const auto original = game_.Has(candidate) ? game_.ReadFile(candidate, kMaxGameFileBytes)
                                                               : std::nullopt;
                    const auto gameModel = original ? gff::Read(*original) : std::nullopt;
                    const std::u16string gameMesh = gameModel ? ModelMeshName(*gameModel) : std::u16string();
                    // A model replacing a different game model keeps that model's numbering, so it
                    // isn't renumbered as the mesh's model.
                    const std::string own = Lower(Utf8(job.target.filename()));
                    if (own != candidate && game_.Has(own))
                        continue;
                    if (gameModel && gameModel->IsX360() &&
                        LowerName(gameMesh) == mesh)
                        meshModels_.emplace(job.target, candidate);
                }
                modFiles_ = std::move(names);
                // These files are read and counted again when they're converted.
                readBytes_ = readBefore;
            }

            // Whether every head model a PC morph names draws one of the game's meshes, which
            // the mod doesn't replace: the mod's models found by FindMeshModels, or game models
            // whose mesh isn't in the mod. Only then are the morph's vertices the PC version of
            // the game's head (a morph for the mod's own head mesh already fits it).
            bool MorphDrawsGameHeads(const gff::File& morph)
            {
                const auto* models = morph.root.Find(kMorphModels);
                if (!models)
                    return false;
                for (const auto& item : models->items)
                {
                    if (item.kind != gff::Value::Kind::String || item.text.empty() || item.text.size() > kMaxNameLength)
                        continue;
                    const std::string file = LowerName(item.text) + ".mmh";
                    if (modFiles_.contains(file))
                    {
                        const bool drawsGameMesh = std::ranges::any_of(meshModels_, [&](const auto& entry) {
                            return Lower(Utf8(entry.first.filename())) == file;
                        });
                        if (!drawsGameMesh)
                            return false;
                        continue;
                    }
                    const auto original = game_.Has(file) ? game_.ReadFile(file, kMaxGameFileBytes) : std::nullopt;
                    const auto gameModel = original ? gff::Read(*original) : std::nullopt;
                    if (!gameModel)
                        continue;
                    const std::u16string mesh = ModelMeshName(*gameModel);
                    if (modFiles_.contains(LowerName(mesh)))
                        return false;
                }
                return true;
            }

            // Whether a job's .mmh is for a distant model: a copy made here, or the mod's own.
            bool IsDistant(const Job& job) const
            {
                if (const auto borrowed = borrowedRigs_.find(job.target); borrowed != borrowedRigs_.end())
                    return !borrowed->second.ends_with("_0.mmh");
                const std::string stem = Lower(Utf8(job.target.stem()));
                return job.distant || stem.ends_with("_2") || stem.ends_with("_3");
            }

            // A new model has no game model of its own. Nearly all of a playable race's models
            // are numbered like its nude body at each detail level, so a model with every bone
            // of that rig takes its numbers. Whether it could (others keep the PC's). A name's
            // _2 or _3 is a detail level only beside its _0: alone, it may be a style.
            bool BorrowRig(const Job& job, const gff::File& model)
            {
                const std::string stem = Lower(Utf8(job.target.stem()));
                constexpr std::string_view kRaces[] = { "hf_", "hm_", "ef_", "em_", "df_", "dm_", "qm_" };
                if (!std::ranges::any_of(kRaces, [&](std::string_view race) { return stem.starts_with(race); }))
                    return false;
                const bool lod = stem.ends_with("_2") || stem.ends_with("_3");
                const fs::path detail = job.target.parent_path() /
                    FromUtf8(stem.substr(0, stem.size() - (lod ? 1 : 0)) + (lod ? "0.mmh" : ""));
                const bool distant = lod && std::ranges::any_of(jobs_, [&](const Job& other) {
                    return Lower(Utf8(other.target)) == Lower(Utf8(detail));
                });
                const char level = distant ? stem.back() : '0';
                const std::string name = fmt::format("{}_arm_nuda_{}.mmh", stem.substr(0, 2), level);
                const auto original = game_.ReadFile(name, kMaxGameFileBytes);
                const auto reference = original ? gff::Read(*original) : std::nullopt;
                if (!reference || !reference->IsX360() || !HasBonesOf(model, *reference))
                    return false;
                gff::File attempt = model;
                if (ConvertSkeleton(attempt, *reference, distant))
                    return false;
                borrowedRigs_.emplace(job.target, name);
                return true;
            }

            // Body mods often ship a playable race's nude body meshes without their models, which
            // the PC game has: their vertices index the PC model's palette. Such a mesh gets its
            // model made from the game's (MakeBodyModel), unless the mod has one of that name.
            void AddBodyModels()
            {
                const auto readBefore = readBytes_;
                // The mod's file names: what it converts, and what's already there (a model
                // in the 360's format, say), which the game would find as well.
                std::set<std::string> names;
                for (const Job& job : jobs_)
                    names.insert(Lower(Utf8(job.target.filename())));
                std::error_code ec;
                for (auto it = fs::recursive_directory_iterator(mod_, ec);
                     !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                {
                    if (std::error_code fileEc; it->is_regular_file(fileEc))
                        names.insert(Lower(Utf8(it->path().filename())));
                }
                const size_t count = jobs_.size();
                size_t added = 0;
                for (size_t i = 0; i < count; ++i)
                {
                    if (Stopped())
                        return;
                    const std::string mesh = Lower(Utf8(jobs_[i].target.filename()));
                    const auto model = PcBodyModel(mesh);
                    if (!model || names.contains(*model) || !game_.Has(*model))
                        continue;
                    // Only a PC mesh with bones: one already in the 360's format keeps the game's model.
                    const auto data = Load(jobs_[i]);
                    const auto file = data && IsPcGff(*data) ? gff::Read(*data) : std::nullopt;
                    if (!file || !IsSkinned(*file))
                        continue;
                    Job job{ Kind::BodyModel, jobs_[i].source, jobs_[i].archive, jobs_[i].entry,
                        fmt::format("{} (its model)", jobs_[i].label), jobs_[i].target.parent_path() / FromUtf8(*model) };
                    job.mesh = mesh;
                    names.insert(*model);
                    const size_t before = jobs_.size();
                    AddJob(std::move(job));
                    added += jobs_.size() - before;
                }
                // These files are read and counted again when they're converted.
                readBytes_ = readBefore;
                if (added)
                    result_.notes.push_back(fmt::format("{} body mesh{} came without {} PC model{}, which the PC game "
                        "has: made {} from the game's own.", added, added == 1 ? "" : "es", added == 1 ? "its" : "their",
                        added == 1 ? "" : "s", added == 1 ? "it" : "them"));
            }

            // A BodyModel job's model: the game's model of its mesh, with the PC model's palette
            // order. Its bones keep the 360's numbers, which ConvertSkeleton matches by name.
            std::optional<gff::File> MakeBodyModel(const Job& job, std::optional<std::string>& error)
            {
                const auto name = PcBodyModel(job.mesh);
                const auto original = name ? game_.ReadFile(*name, kMaxGameFileBytes) : std::nullopt;
                auto model = original ? gff::Read(*original) : std::nullopt;
                if (!model || !model->IsX360())
                {
                    error = "the game's copy of this model can't be read; check the game's files";
                    return std::nullopt;
                }
                if (auto problem = UsePcBodyPalette(*model, job.mesh))
                {
                    error = *problem;
                    return std::nullopt;
                }
                return model;
            }

            // A BodyModel job's file: its model, numbered as the game model it replaces (a
            // distant one's, for a copy).
            std::variant<std::vector<uint8_t>, std::string> ConvertBodyModel(const Job& job)
            {
                try
                {
                    std::optional<std::string> error;
                    auto model = MakeBodyModel(job, error);
                    std::optional<gff::File> reference;
                    if (model)
                        reference = GameModel(job, error);
                    if (!error && !reference)
                        error = "the game has no model of this name";
                    if (!error)
                        error = ConvertSkeleton(*model, *reference, IsDistant(job));
                    if (error)
                        return *error;
                    return gff::WriteX360(*model, model->templates);
                }
                catch (const std::bad_alloc&)
                {
                    return std::string("it's too big to convert");
                }
                catch (const std::exception& error)
                {
                    return fmt::format("it can't be made: {}", error.what());
                }
            }

            // A job's name in messages (a copy shares its original's label).
            static std::string Named(const Job& job)
            {
                return job.distant ? fmt::format("{} (as {})", job.label, Utf8(job.target.filename())) : job.label;
            }

            // A .msh's vertices index the bone palette of its PC .mmh, not the console
            // model's, so a skinned mesh replacing a game file can't go without that model.
            // Checked before anything is converted, along with every model's skeleton;
            // also notes which files must not simply be left out if they fail (skinned_).
            bool CheckSkeletons()
            {
                const auto readBefore = readBytes_;
                std::map<std::string, bool> modelMeshes;   // mesh file names, whether their model has bones
                size_t unmatched = 0, borrowed = 0, gameMeshes = 0;
                for (const Job& job : jobs_)
                {
                    if (Stopped())
                        return false;
                    if (Lower(Utf8(job.target.extension())) != ".mmh")
                        continue;
                    std::optional<std::string> error;
                    std::optional<gff::File> model;
                    if (job.kind == Kind::BodyModel)
                        model = MakeBodyModel(job, error);
                    else if (const auto data = Load(job); data && IsPcGff(*data))
                        model = gff::Read(*data);
                    if (error)
                    {
                        result_.problems.push_back(fmt::format("{}: {}. No files were changed.", Named(job), *error));
                        return false;
                    }
                    if (!model)
                        continue;
                    const bool rigged = HasSkeleton(*model);
                    if (!job.distant)
                    {
                            const std::u16string meshName = ModelMeshName(*model);
                        if (meshName.size() <= kMaxNameLength)
                            modelMeshes[LowerName(meshName)] |= rigged;
                        modelMeshes[Lower(Utf8(job.target.stem())) + ".msh"] |= rigged;
                    }
                    auto reference = GameModel(job, error);
                    const auto meshModel = meshModels_.find(job.target);
                    if (!reference && !error && rigged && meshModel != meshModels_.end())
                    {
                        // Numbered as the game's model of its mesh.
                        borrowedRigs_.emplace(job.target, meshModel->second);
                        reference = GameModel(job, error);
                    }
                    else if (!reference && !error && rigged && BorrowRig(job, *model))
                    {
                        ++borrowed;
                        reference = GameModel(job, error);
                    }
                    if (reference)
                        error = ConvertSkeleton(*model, *reference, IsDistant(job));
                    if (reference && !error && meshModel != meshModels_.end())
                    {
                        if (auto gameMeshModel = MeshModel(job, error))
                            error = UseGameMeshPalettes(*model, *gameMeshModel);
                        if (!error)
                            ++gameMeshes;
                    }
                    if (error)
                    {
                        result_.problems.push_back(fmt::format("{}: {}. No files were changed.", Named(job), *error));
                        return false;
                    }
                    if (rigged)
                        skinned_.insert(job.label);
                    if (rigged && !reference)
                        ++unmatched;
                }
                for (const Job& job : jobs_)
                {
                    if (Stopped())
                        return false;
                    if (Lower(Utf8(job.target.extension())) != ".msh")
                        continue;
                    const std::string name = Lower(Utf8(job.target.filename()));
                    if (const auto model = modelMeshes.find(name); model != modelMeshes.end())
                    {
                        if (model->second)
                            skinned_.insert(job.label);
                        continue;
                    }
                    const auto data = Load(job);
                    const auto mesh = data && IsPcGff(*data) ? gff::Read(*data) : std::nullopt;
                    if (!mesh || !IsSkinned(*mesh))
                        continue;
                    if (!game_.Has(name))
                    {
                        ++unmatched;
                        continue;
                    }
                    result_.problems.push_back(fmt::format("{}: this skinned mesh needs its PC model (.mmh), which is "
                        "missing from the mod or can't be read. Add it and convert again. No files were changed.", job.label));
                    return false;
                }
                // These files are read and counted again when they're converted.
                readBytes_ = readBefore;
                if (gameMeshes == 1)
                    result_.notes.push_back("1 model draws the game's own mesh (not in the mod), so it takes its bone "
                        "numbers and order from the game's model of that mesh.");
                else if (gameMeshes)
                    result_.notes.push_back(fmt::format("{} models draw the game's own meshes (not in the mod), so they "
                        "take their bone numbers and order from the game's models of those meshes.", gameMeshes));
                if (borrowed)
                    result_.notes.push_back(fmt::format("{} new model{} the bone numbers of the game's nude body of "
                        "the same race.", borrowed, borrowed == 1 ? " takes" : "s take"));
                if (unmatched)
                    result_.notes.push_back(fmt::format("{} skinned file{} no game model to take bone numbers from, "
                        "so {} the PC version's and may look wrong in the game (twisted limbs).",
                        unmatched, unmatched == 1 ? " has" : "s have", unmatched == 1 ? "it keeps" : "they keep"));
                return true;
            }

            // Menu atlases replacing the game's: the 360 version's menus name their pictures
            // differently, and use some the PC's don't have, so a PC layout fails them.
            // Where the mod's pages have every picture of the game's layout in its place,
            // the game's layout is used with them; otherwise the atlas is left out.
            void FixAtlases()
            {
                constexpr uint32_t kMaxLayoutBytes = 1 << 20;
                struct Layout
                {
                    std::string name, label;
                    std::optional<std::vector<uint8_t>> data;
                    std::optional<fs::path> loose;   // or it's a job's
                };
                std::vector<Layout> layouts;
                for (const fs::path& path : atlases_)
                    layouts.push_back({ Lower(Utf8(path.filename())), Relative(path, mod_),
                        ReadAll(path, kMaxLayoutBytes), path });
                for (const Job& job : jobs_)
                {
                    if (const std::string name = Lower(Utf8(job.target.filename())); IsAtlasLayout(name))
                        layouts.push_back({ name, job.label, Load(job), std::nullopt });
                }
                std::set<std::string> drop;   // the lower-case names (without extensions) of jobs' targets
                for (const Layout& layout : layouts)
                {
                    if (Stopped())
                        return;
                    const auto own = game_.ReadFile(layout.name, kMaxLayoutBytes);
                    if (!own || !layout.data)
                        continue;   // A new atlas, whose layout is the mod's own.
                    const auto text = [](const std::vector<uint8_t>& data) {
                        return std::string_view(reinterpret_cast<const char*>(data.data()), data.size());
                    };
                    const std::string atlas = layout.name.substr(0, layout.name.size() - strlen("_dat.xml"));
                    const auto places = AtlasPlaces(text(*layout.data));
                    // The mod's layout goes, either way.
                    if (layout.loose)
                        aside_.push_back(*layout.loose);
                    drop.insert(atlas + "_dat");
                    if (std::ranges::includes(places, AtlasPlaces(text(*own))))
                    {
                        result_.notes.push_back(fmt::format("Its menu atlas {} uses the Xbox 360 version's layout, "
                                                            "whose pictures are in the same places.",
                            atlas));
                        continue;
                    }
                    result_.leftOut.push_back(fmt::format("{}: its menu atlas ({}) is laid out differently from the "
                                                          "Xbox 360 version's, whose menus would fail with it",
                        layout.label, atlas));
                    // Its pages too.
                    for (const Job& job : jobs_)
                    {
                        const std::string stem = Lower(Utf8(job.target.stem()));
                        if (job.kind == Kind::Texture && stem.starts_with(atlas + "_"))
                            drop.insert(stem);
                    }
                }
                if (drop.empty())
                    return;
                std::erase_if(jobs_, [&](const Job& job) { return drop.contains(Lower(Utf8(job.target.stem()))); });
                targets_.clear();
                for (size_t i = 0; i < jobs_.size(); ++i)
                    targets_.emplace(Lower(Utf8(jobs_[i].target)), i);
            }

            // Textures the mod's materials use as normal maps (or named like one).
            void MarkNormalMaps()
            {
                std::set<std::string> normalMaps;
                auto find = [&](const std::optional<std::vector<uint8_t>>& data) {
                    if (data)
                        FindNormalMaps(std::string_view(reinterpret_cast<const char*>(data->data()), data->size()),
                            normalMaps);
                };
                for (const Job& job : jobs_)
                {
                    if (Lower(Utf8(job.target.extension())) == ".mao" && !Stopped())
                        find(Load(job));
                }
                for (const fs::path& material : materials_)
                {
                    if (!Stopped())
                        find(Counted(ReadAll(material, kMaxFileBytes)));
                }
                for (Job& job : jobs_)
                {
                    const std::string stem = Lower(Utf8(job.target.stem()));
                    job.texture.normalMap =
                        job.kind == Kind::Texture && (normalMaps.contains(stem) || LooksLikeNormalMap(stem));
                }
            }

            // Textures whose longer side is over kMaxTextureSide lose their largest mip levels
            // until it isn't (see kMaxTextureSide).
            void CapTextureSizes()
            {
                constexpr size_t kDdsHeaderBytes = 128;
                const auto readBefore = readBytes_;
                size_t reduced = 0, kept = 0;
                std::string example;
                for (Job& job : jobs_)
                {
                    if (Stopped())
                        break;
                    if (job.kind != Kind::Texture || Lower(Utf8(job.target.stem())).starts_with("atl_"))
                        continue;
                    // A loose file's header is read alone; an archived one is read whole (Load).
                    const auto header = job.archive >= 0 ? Load(job)
                                                         : std::optional(mods::ReadHead(job.source, kDdsHeaderBytes));
                    if (!header || header->size() < kDdsHeaderBytes || memcmp(header->data(), "DDS ", 4) != 0)
                        continue;   // (ConvertTexture says what's wrong with it.)
                    const uint32_t height = ui::ReadLE32(*header, 12), width = ui::ReadLE32(*header, 16);
                    const uint32_t levels = std::max(ui::ReadLE32(*header, 28), 1u);
                    uint32_t side = std::max(width, height), drop = 0;
                    if (side <= kMaxTextureSide)
                        continue;
                    while (side > kMaxTextureSide && drop + 1 < levels)
                    {
                        side >>= 1;
                        ++drop;
                    }
                    if (side > kMaxTextureSide)
                    {
                        ++kept;
                        continue;
                    }
                    job.texture.dropLevels = drop;
                    if (reduced++ == 0)
                        example = fmt::format("{} ({}x{} to {}x{})", job.label, width, height,
                            std::max(width >> drop, 1u), std::max(height >> drop, 1u));
                }
                // These files are read and counted again when they're converted.
                readBytes_ = readBefore;
                if (reduced)
                    result_.notes.push_back(fmt::format("Shrank {} texture{} larger than {}x{}, such as {}: the "
                        "Xbox 360 has 512 MB of memory for everything, and at full size they could run the game out "
                        "of it and crash it.", reduced, reduced == 1 ? "" : "s", kMaxTextureSide, kMaxTextureSide,
                        example));
                if (kept)
                    result_.notes.push_back(fmt::format("{} texture{} bigger than {}x{} {} no smaller copies (mip "
                        "levels) to use, so {} full size and may run the game out of memory.", kept,
                        kept == 1 ? "" : "s", kMaxTextureSide, kMaxTextureSide, kept == 1 ? "has" : "have",
                        kept == 1 ? "it stays" : "they stay"));
            }

            // Where the mod replaces a game file the 360 version has smaller copies of
            // (for distant models), the same copies of the mod's.
            void AddDistantCopies()
            {
                // The mod's own materials (XML, the same on both) are copied as they are.
                const size_t count = jobs_.size();
                std::vector<Job> materials;
                for (const fs::path& material : materials_)
                    materials.push_back({ Kind::Other, material, -1, 0, Relative(material, mod_), material });
                size_t added = 0;
                for (size_t i = 0; i < count + materials.size(); ++i)
                {
                    const Job base = i < count ? jobs_[i] : materials[i - count];
                    const std::string name = Lower(Utf8(base.target.filename()));
                    if (!game_.Has(name))
                        continue;
                    const std::string stem = Lower(Utf8(base.target.stem()));
                    const std::string extension = Lower(Utf8(base.target.extension()));
                    std::vector<std::pair<std::string, uint32_t>> copies;   // name, mips left out
                    if ((extension == ".mmh" || extension == ".phy") && stem.ends_with("_0"))
                    {
                        for (char level : { '1', '2', '3' })
                            copies.push_back({ stem.substr(0, stem.size() - 1) + level + extension, 0 });
                    }
                    else if (extension == ".mao")
                    {
                        copies.push_back({ stem + "_l2.mao", 0 });
                        copies.push_back({ stem + "_l3.mao", 0 });
                    }
                    else if (base.kind == Kind::Texture)
                    {
                        copies.push_back({ stem + "l2.xds", 1 });
                        copies.push_back({ stem + "l3.xds", 2 });
                    }
                    for (const auto& [copyName, drop] : copies)
                    {
                        if (!game_.Has(copyName))
                            continue;
                        Job copy = base;
                        copy.target = copy.target.parent_path() / FromUtf8(copyName);
                        // (After any levels CapTextureSizes dropped from the mod's own.)
                        copy.texture.dropLevels += drop;
                        copy.distant = true;
                        const size_t before = jobs_.size();
                        AddJob(std::move(copy));
                        added += jobs_.size() - before;
                    }
                }
                if (added)
                    result_.notes.push_back(fmt::format("Made {} smaller cop{} of the game files it replaces for "
                                                        "distant models, as the Xbox 360 version has.",
                        added, added == 1 ? "y" : "ies"));
            }

            // Converts every job to a file in the work folder; false if none could be.
            bool ConvertAll()
            {
                const Catalog catalog = BuildCatalog();
                const fs::path out = work_.Dir() / L"out";
                std::error_code ec;
                fs::create_directories(out, ec);
                std::set<std::string> failed;   // labels, once each
                size_t morphsFixed = 0, morphsAlone = 0;
                std::vector<std::string> reshapedMorphs;   // labels
                for (size_t i = 0; i < jobs_.size(); ++i)
                {
                    Job& job = jobs_[i];
                    if (Stopped())
                        return false;
                    if (failed.contains(job.label))
                        continue;
                    const auto data = job.kind == Kind::BodyModel ? std::optional<std::vector<uint8_t>>() : Load(job);
                    if (tooMuch_)
                    {
                        result_.problems.push_back(fmt::format("It unpacks to more than {} GB, more than a mod "
                                                               "could hold: it may be damaged.",
                            kMaxReadBytes >> 30));
                        return false;
                    }
                    std::variant<std::vector<uint8_t>, std::string> converted;
                    if (job.kind == Kind::BodyModel)
                        converted = ConvertBodyModel(job);
                    else if (!data)
                        converted = std::string("it can't be read");
                    else if (job.kind == Kind::Texture)
                        converted = ConvertTexture(*data, job.texture);
                    else if (IsPcGff(*data))
                    {
                        std::optional<std::string> gameError;
                        std::optional<gff::File> gameModel, meshModel, gameMorph;
                        const std::string extension = Lower(Utf8(job.target.extension()));
                        if (extension == ".mmh")
                        {
                            gameModel = GameModel(job, gameError);
                            if (!gameError)
                                meshModel = MeshModel(job, gameError);
                        }
                        else if (extension == ".mor")
                        {
                            const auto original = game_.ReadFile(Lower(Utf8(job.target.filename())), kMaxGameFileBytes);
                            gameMorph = original ? gff::Read(*original) : std::nullopt;
                            if (gameMorph && !gameMorph->IsX360())
                                gameMorph.reset();
                            if (!gameMorph)
                                ++morphsAlone;
                            // A morph for the mod's own head mesh fits it as it is.
                            else if (const auto morph = gff::Read(*data); !morph || !MorphDrawsGameHeads(*morph))
                                gameMorph.reset();
                        }
                        MorphFix morphFix;
                        if (gameError)
                            converted = *gameError;
                        else
                            converted = ConvertGff(*data, catalog, job.label, gameModel ? &*gameModel : nullptr,
                                IsDistant(job), meshModel ? &*meshModel : nullptr, gameMorph ? &*gameMorph : nullptr,
                                &morphFix);
                        if (morphFix.parts && std::holds_alternative<std::vector<uint8_t>>(converted))
                        {
                            ++morphsFixed;
                            if (morphFix.reshaped)
                                reshapedMorphs.push_back(job.label);
                        }
                    }
                    else
                        converted = *data;
                    if (auto* error = std::get_if<std::string>(&converted))
                    {
                        if (skinned_.contains(job.label))
                        {
                            result_.problems.push_back(fmt::format("{}: {}. A skinned model and its mesh must be "
                                "converted together. No files were changed.", Named(job), *error));
                            return false;
                        }
                        failed.insert(job.label);
                        result_.leftOut.push_back(fmt::format("{}: {}", job.label, *error));
                        continue;
                    }
                    const auto& bytes = std::get<std::vector<uint8_t>>(converted);
                    const uintmax_t free = fs::space(out, ec).available;
                    if (!ec && free < kMinFreeBytes + bytes.size())
                    {
                        result_.problems.push_back("The drive is nearly full.");
                        return false;
                    }
                    job.temp = out / std::to_wstring(i);
                    if (!WriteAll(job.temp, bytes))
                    {
                        result_.problems.push_back(fmt::format("Can't write {}.", Relative(job.target, mod_)));
                        return false;
                    }
                }
                if (!jobs_.empty() && std::ranges::all_of(jobs_, [](const Job& job) { return job.temp.empty(); }))
                {
                    result_.problems.push_back("None of its files could be converted.");
                    return false;
                }
                if (morphsFixed)
                    result_.notes.push_back(fmt::format("{} face morph{} made for the PC version's head meshes, whose "
                        "vertices the Xbox 360's are in another order: {} the game's own face shape{} with the mod's "
                        "models and textures.", morphsFixed, morphsFixed == 1 ? " was" : "s were",
                        morphsFixed == 1 ? "it takes" : "they take", morphsFixed == 1 ? "" : "s"));
                if (!reshapedMorphs.empty())
                    result_.notes.push_back(fmt::format("{} of those face morphs changed the face's shape ({}), which can't be "
                        "converted: {} the game's.", reshapedMorphs.size(),
                        reshapedMorphs.size() == 1 ? reshapedMorphs.front()
                                                   : fmt::format("{} and others", reshapedMorphs.front()),
                        reshapedMorphs.size() == 1 ? "that face keeps" : "those faces keep"));
                if (morphsAlone)
                    result_.notes.push_back(fmt::format("{} face morph{} no game morph of the same name to take the "
                        "Xbox 360's vertex order from (a character without one in the base game): if {} made for the "
                        "PC's head meshes, the game shows {} plain head{}.", morphsAlone, morphsAlone == 1 ? " has" : "s have",
                        morphsAlone == 1 ? "it's" : "they're", morphsAlone == 1 ? "that character's" : "those characters'",
                        morphsAlone == 1 ? "" : "s"));
                return true;
            }

            // The game's layouts for every struct of the mod's GFF files, from the game's
            // files with the same extensions: until every struct has an exact match, or
            // kMaxFruitlessGameFiles in a row add none.
            Catalog BuildCatalog()
            {
                std::set<std::string> extensions;
                std::set<std::string> wanted;
                for (const Job& job : jobs_)
                {
                    if (Stopped())
                        return {};
                    if (job.kind != Kind::Other || job.distant)
                        continue;
                    const auto data = LoadTemplates(job);
                    if (!data || !IsPcGff(*data))
                        continue;
                    auto templates = gff::ReadTemplates(*data);
                    if (!templates)
                        continue;
                    // As they'll be.
                    ConvertCurveTemplates(*templates);
                    extensions.insert(Lower(Utf8(job.target.extension())));
                    gff::Fourcc type;
                    memcpy(type.data(), data->data() + 12, 4);
                    for (const gff::Template& tpl : *templates)
                        wanted.insert(ExactKey(type, tpl));
                }
                Catalog catalog;
                if (extensions.empty())
                    return catalog;
                int fruitless = 0;
                std::error_code ec;
                for (const auto& archive : fs::directory_iterator(gameRoot_ / "packages" / "core" / "data", ec))
                {
                    if (Lower(Utf8(archive.path().extension())) != ".erf")
                        continue;
                    const auto erf = ui::ErfArchive::Open(archive.path());
                    if (!erf)
                        continue;
                    for (const auto& entry : erf->Entries())
                    {
                        if (Stopped() || wanted.empty() || fruitless >= kMaxFruitlessGameFiles)
                            return catalog;
                        const size_t dot = entry.name.rfind('.');
                        if (dot == std::string::npos || !extensions.contains(Lower(entry.name.substr(dot))))
                            continue;
                        const auto data = erf->Read(entry, kMaxGameFileBytes);
                        if (!data || data->size() < 28 || memcmp(data->data(), "GFF V4.0", 8) != 0)
                            continue;
                        catalog.Add(*data);
                        const size_t before = wanted.size();
                        std::erase_if(wanted, [&](const std::string& key) { return catalog.Has(key); });
                        fruitless = wanted.size() < before ? 0 : fruitless + 1;
                    }
                }
                return catalog;
            }

            // Sets the PC files aside and puts the converted ones in their place (or
            // nothing changes).
            void PutInPlace()
            {
                std::error_code ec;
                const fs::path originals = OriginalsFolder(mod_);
                std::vector<std::pair<fs::path, fs::path>> moved;   // (from, to), to undo
                std::vector<fs::path> placed;   // targets that weren't there before
                auto undo = [&] {
                    for (const fs::path& target : placed)
                        fs::remove(target, ec);
                    for (auto it = moved.rbegin(); it != moved.rend(); ++it)
                        fs::rename(it->second, it->first, ec);
                };
                for (const fs::path& path : aside_)
                {
                    const fs::path to = originals / path.lexically_relative(mod_);
                    fs::create_directories(to.parent_path(), ec);
                    if (!ec)
                        fs::rename(path, to, ec);
                    if (ec)
                    {
                        result_.problems.push_back(
                            fmt::format("Can't move {} aside: {}", Relative(path, mod_), ec.message()));
                        undo();
                        return;
                    }
                    moved.emplace_back(path, to);
                }
                for (Job& job : jobs_)
                {
                    if (job.temp.empty())
                        continue;
                    const bool replaces = std::ranges::find(aside_, job.target) != aside_.end();
                    fs::create_directories(job.target.parent_path(), ec);
                    if (!ec)
                        fs::rename(job.temp, job.target, ec);
                    if (ec)
                    {
                        result_.problems.push_back(
                            fmt::format("Can't put {} in place: {}", Relative(job.target, mod_), ec.message()));
                        undo();
                        return;
                    }
                    job.temp.clear();
                    if (!replaces)
                        placed.push_back(job.target);
                    ++result_.files;
                }
                result_.converted = true;
                LOGI("Mod {}: converted from the PC version: {} files written, {} left out (the originals are in {})",
                    Utf8(mod_.filename()), result_.files, result_.leftOut.size(), Utf8(originals));
            }

            const fs::path mod_, gameRoot_;
            const GameFiles& game_;
            const std::stop_token stop_;
            ConvertResult& result_;
            bool stopped_ = false;
            // Unpacked packages and converted files (removed at the end).
            const LockedFolder work_;
            int unpacked_ = 0;
            uint64_t readBytes_ = 0;
            bool tooMuch_ = false;   // more than kMaxReadBytes
            std::set<std::string> skinned_;   // labels of the files with bones, which can't be left out
            std::map<fs::path, std::string> borrowedRigs_;   // new models' targets, the game models they follow
            std::map<fs::path, std::string> meshModels_;     // models drawing a game mesh: the game's model of it
            std::set<std::string> modFiles_;                 // the mod's file names, lowercase (FindMeshModels)
            // The add-ins that extend a campaign, by lower-case UID (ReadAddins), and those
            // whose files are converted.
            struct Addin
            {
                std::string uid, name, extends, title, description;
                int priority = 100, type = 1;
            };
            std::map<std::string, Addin> addins_;
            std::set<std::string> usedAddins_;               // lower-case UIDs
            std::optional<fs::path> addinsManifest_;         // addins/manifest.xml from converting before
            std::vector<PcArchive> archives_;
            std::vector<Job> jobs_;
            std::unordered_map<std::string, size_t> targets_;   // lower-case target -> job
            std::vector<fs::path> aside_;   // the mod's PC files, moved to originals
            std::vector<fs::path> materials_;   // the mod's loose .mao files
            std::vector<fs::path> atlases_;     // its loose menu atlas layouts
            // Add-in module files left out: more than text, and text (talk tables).
            bool moduleContent_ = false, moduleText_ = false;
            std::optional<fs::path> manifest_;   // an unpacked package's
        };
    }

    ConvertResult ConvertPcMod(const fs::path& modFolder, const fs::path& gameRoot, std::stop_token stop,
        const GameFiles* game)
    {
        ConvertResult result;
        std::optional<GameFiles> read;
        if (!game)
            game = &read.emplace(GameFiles::Read(gameRoot, stop));
        Conversion(modFolder, gameRoot, *game, stop, result).Run();
        return result;
    }

    void CleanUpConversions(const fs::path& modsRoot)
    {
        RemoveUnlockedFolders(modsRoot / kWorkFolder);
    }
}
