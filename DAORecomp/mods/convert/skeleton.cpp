#include "stdafx.h"
#include "mods/convert/mesh.h"
#include "text.h"

#include <set>

namespace dao::mods::convert
{
    namespace
    {
        // Model fields.
        constexpr uint32_t kName = 6000, kMeshName = 6005, kBoneIndex = 6254, kBonePalette = 6255, kBoneCount = 6256;
        constexpr uint32_t kNoBone = 0xFFFFFFFF;
        // Far more than a real rig has; keeps the search for retained ancestors short on a damaged file.
        constexpr uint32_t kMaxBones = 1024;

        std::u16string Text(const gff::Value& value, uint32_t field)
        {
            const auto* name = value.Find(field);
            if (!name || name->kind != gff::Value::Kind::String)
                return {};
            auto text = name->text;
            while (!text.empty() && text.back() == 0)
                text.pop_back();
            return text;
        }

        std::u16string Name(const gff::Value& value)
        {
            return Text(value, kName);
        }

        std::string Printable(const std::u16string& name)
        {
            return WideToUtf8(std::wstring(name.begin(), name.begin() + std::min<size_t>(name.size(), 64)));
        }

        template<class Value, class Visit>
        void Walk(Value& value, const Visit& visit)
        {
            visit(value);
            for (auto& field : value.fields)
                Walk(field.value, visit);
            for (auto& item : value.items)
                Walk(item, visit);
        }

        // The console rig omits the ring and little fingers. Its own hand meshes
        // animate those fingers with the corresponding middle-finger joints.
        std::u16string ConsoleFinger(std::u16string name)
        {
            for (const auto part : { std::u16string_view(u"RingFinger"), std::u16string_view(u"PinkFinger") })
                if (const auto at = name.find(part); at != std::u16string::npos)
                {
                    name.replace(at, part.size(), u"MiddleFinger");
                    break;
                }
            return name;
        }

        // The PC version's models of the playable races' nude body parts: the mesh each
        // one uses, and its palette (the bones its mesh's vertices index, in order). Body
        // mods often ship only these meshes, since the PC game has the models; this
        // version's are numbered and ordered differently. From the PC game's
        // modelhierarchies.erf (each model has one skinned mesh).
        struct PcBody
        {
            std::string_view mesh, model;
            std::u16string_view palette;   // bone names, separated by commas
        };
        constexpr PcBody kPcBodies[] = {
            { "hf_arm_nud_0.msh", "hf_arm_nuda_0.mmh",
                u"LowerBack,Pelvis,Chest,LeftHip,Chest1,Chest2,LeftCollar,RightCollar,RightShoulder,"
                u"LeftShoulder,RightShoulderTwist1,RightShoulderTwist2,RightHip,RightHipTwist1,"
                u"LeftHipTwist1,RightElbow,RightElbowTwist1,RightKnee,LeftShoulderTwist1,"
                u"LeftShoulderTwist2,LeftElbow,LeftElbowTwist1,LeftKnee" },
            { "hf_boo_nud_0.msh", "hf_boo_nuda_0.mmh",
                u"RightKnee,RightHip,RightAnkle,RightToe,LeftKnee,LeftHip,LeftAnkle,LeftToe" },
            { "hf_glv_nud_0.msh", "hf_glv_nuda_0.mmh",
                u"RightElbowTwist1,RightElbow,RightElbowTwist2,RightWrist,RightIndexFinger2,"
                u"RightThumbFinger,RightThumbFinger1,RightThumbFinger2,RightMiddleFinger,RightIndexFinger,"
                u"RightPinkFinger,RightIndexFinger1,RightRingFinger,RightMiddleFinger2,RightMiddleFinger1,"
                u"RightRingFinger2,RightRingFinger1,RightPinkFinger2,RightPinkFinger1,LeftElbowTwist1,"
                u"LeftElbow,LeftElbowTwist2,LeftWrist,LeftIndexFinger2,LeftThumbFinger,LeftThumbFinger1,"
                u"LeftThumbFinger2,LeftMiddleFinger,LeftIndexFinger,LeftPinkFinger,LeftIndexFinger1,"
                u"LeftRingFinger,LeftMiddleFinger2,LeftMiddleFinger1,LeftRingFinger2,LeftRingFinger1,"
                u"LeftPinkFinger2,LeftPinkFinger1" },
            { "hm_arm_nud_0.msh", "hm_arm_nuda_0.mmh",
                u"Chest,LowerBack,Pelvis,Chest1,RightShoulder,LeftShoulder,Chest2,RightCollar,LeftCollar,"
                u"RightHip,RightHipTwist1,RightShoulderTwist1,LeftHip,LeftHipTwist1,RightShoulderTwist2,"
                u"RightElbowTwist1,RightElbow,RightElbowTwist2,RightKnee,LeftShoulderTwist1,"
                u"LeftShoulderTwist2,LeftElbowTwist1,LeftElbow,LeftElbowTwist2,LeftKnee" },
            { "hm_boo_nud_0.msh", "hm_boo_nuda_0.mmh",
                u"RightKnee,RightHip,RightHipTwist1,RightAnkle,RightToe,LeftKnee,LeftHip,LeftHipTwist1,"
                u"LeftAnkle,LeftToe" },
            { "hm_glv_nud_0.msh", "hm_glv_nuda_0.mmh",
                u"RightElbow,RightElbowTwist1,RightElbowTwist2,RightShoulder,RightWrist,RightThumbFinger,"
                u"RightIndexFinger2,RightIndexFinger1,RightRingFinger,RightMiddleFinger,RightPinkFinger,"
                u"RightIndexFinger,RightThumbFinger1,RightThumbFinger2,RightPinkFinger1,"
                u"RightMiddleFinger1,RightRingFinger1,RightMiddleFinger2,RightRingFinger2,"
                u"RightPinkFinger2,LeftElbow,LeftElbowTwist1,LeftElbowTwist2,LeftShoulder,LeftWrist,"
                u"LeftThumbFinger,LeftIndexFinger2,LeftIndexFinger1,LeftRingFinger,LeftMiddleFinger,"
                u"LeftPinkFinger,LeftIndexFinger,LeftThumbFinger1,LeftThumbFinger2,LeftPinkFinger1,"
                u"LeftMiddleFinger1,LeftRingFinger1,LeftMiddleFinger2,LeftRingFinger2,LeftPinkFinger2" },
            { "ef_arm_nud_0.msh", "ef_arm_nuda_0.mmh",
                u"FrontPlate,LowerBack,Pelvis,Chest,LeftHip,Chest1,Chest2,LeftCollar,LeftShoulder,"
                u"RightShoulder,RightCollar,LeftShoulderTwist1,LeftShoulderTwist2,RightHip,LeftHipTwist1,"
                u"RightHipTwist1,LeftElbow,LeftElbowTwist1,LeftElbowTwist2,LeftKnee,RightShoulderTwist1,"
                u"RightShoulderTwist2,RightElbow,RightElbowTwist1,RightElbowTwist2,RightKnee" },
            { "ef_boo_nud_0.msh", "ef_boo_nuda_0.mmh",
                u"RightKnee,RightHip,RightAnkle,RightToe,LeftKnee,LeftHip,LeftAnkle,LeftToe" },
            { "ef_glv_nud_0.msh", "ef_glv_nuda_0.mmh",
                u"RightElbow,RightElbowTwist1,RightElbowTwist2,RightWrist,RightThumbFinger,"
                u"RightIndexFinger2,RightThumbFinger1,RightThumbFinger2,RightMiddleFinger,RightRingFinger,"
                u"RightIndexFinger,RightPinkFinger,RightIndexFinger1,RightMiddleFinger2,"
                u"RightMiddleFinger1,RightRingFinger2,RightRingFinger1,RightPinkFinger2,RightPinkFinger1,"
                u"LeftElbowTwist1,LeftElbow,LeftElbowTwist2,LeftWrist,LeftThumbFinger,LeftIndexFinger2,"
                u"LeftThumbFinger1,LeftThumbFinger2,LeftMiddleFinger,LeftRingFinger,LeftIndexFinger,"
                u"LeftPinkFinger,LeftIndexFinger1,LeftMiddleFinger2,LeftMiddleFinger1,LeftRingFinger2,"
                u"LeftRingFinger1,LeftPinkFinger2,LeftPinkFinger1" },
            { "em_arm_nud_0.msh", "em_arm_nuda_0.mmh",
                u"Chest,LowerBack,Pelvis,Chest1,RightShoulder,LeftShoulder,Chest2,RightCollar,RightHip,"
                u"RightHipTwist1,RightShoulderTwist1,LeftHip,LeftCollar,LeftHipTwist1,RightShoulderTwist2,"
                u"RightElbowTwist1,RightElbow,RightElbowTwist2,RightKnee,LeftShoulderTwist1,"
                u"LeftShoulderTwist2,LeftElbowTwist1,LeftElbow,LeftElbowTwist2,LeftKnee" },
            { "em_boo_nud_0.msh", "em_boo_nuda_0.mmh",
                u"RightKnee,RightHip,RightHipTwist1,RightAnkle,RightToe,LeftKnee,LeftHip,LeftHipTwist1,"
                u"LeftAnkle,LeftToe" },
            { "em_glv_nud_0.msh", "em_glv_nuda_0.mmh",
                u"RightElbow,RightElbowTwist1,RightElbowTwist2,RightWrist,RightThumbFinger,"
                u"RightIndexFinger2,RightIndexFinger1,RightRingFinger,RightMiddleFinger,RightPinkFinger,"
                u"RightIndexFinger,RightThumbFinger1,RightThumbFinger2,RightPinkFinger1,"
                u"RightMiddleFinger1,RightRingFinger1,RightMiddleFinger2,RightRingFinger2,"
                u"RightPinkFinger2,LeftElbow,LeftElbowTwist1,LeftElbowTwist2,LeftWrist,LeftThumbFinger,"
                u"LeftIndexFinger2,LeftIndexFinger1,LeftRingFinger,LeftMiddleFinger,LeftPinkFinger,"
                u"LeftIndexFinger,LeftThumbFinger1,LeftThumbFinger2,LeftPinkFinger1,LeftMiddleFinger1,"
                u"LeftRingFinger1,LeftMiddleFinger2,LeftRingFinger2,LeftPinkFinger2" },
            { "df_arm_nud_0.msh", "df_arm_nuda_0.mmh",
                u"LowerBack,Chest,Pelvis,Chest2,Chest1,RightCollar,LeftCollar,RightShoulder,LeftHip,"
                u"RightHip,LeftShoulder,RightElbow,RightElbowTwist1,RightHipTwist1,LeftHipTwist1,"
                u"RightKnee,LeftElbow,LeftElbowTwist1,LeftKnee" },
            { "df_boo_nud_0.msh", "df_boo_nuda_0.mmh",
                u"LeftKnee,LeftHip,LeftAnkle,LeftToe,RightKnee,RightHip,RightAnkle,RightToe" },
            { "df_glv_nud_0.msh", "df_glv_nuda_0.mmh",
                u"LeftElbow,LeftElbowTwist1,LeftElbowTwist2,LeftWrist,LeftThumbFinger,LeftIndexFinger2,"
                u"LeftIndexFinger1,LeftIndexFinger,LeftMiddleFinger,LeftRingFinger,LeftThumbFinger1,"
                u"LeftThumbFinger2,LeftPinkFinger,LeftMiddleFinger1,LeftRingFinger1,LeftMiddleFinger2,"
                u"LeftRingFinger2,LeftPinkFinger2,LeftPinkFinger1,RightElbow,RightElbowTwist1,"
                u"RightElbowTwist2,RightWrist,RightThumbFinger,RightIndexFinger2,RightIndexFinger1,"
                u"RightIndexFinger,RightRingFinger,RightMiddleFinger,RightThumbFinger1,RightThumbFinger2,"
                u"RightPinkFinger,RightMiddleFinger1,RightRingFinger1,RightMiddleFinger2,RightRingFinger2,"
                u"RightPinkFinger2,RightPinkFinger1" },
            { "dm_arm_nud_0.msh", "dm_arm_nuda_0.mmh",
                u"Chest,LowerBack,Chest1,RightShoulder,Chest2,RightCollar,Pelvis,RightHip,RightHipTwist1,"
                u"LeftShoulder,LeftCollar,LeftHip,LeftHipTwist1,RightElbow,RightElbowTwist1,RightKnee,"
                u"LeftElbow,LeftElbowTwist1,LeftKnee" },
            { "dm_boo_nud_0.msh", "dm_boo_nuda_0.mmh",
                u"RightKnee,RightHip,RightAnkle,RightToe,LeftKnee,LeftHip,LeftAnkle,LeftToe" },
            { "dm_glv_nud_0.msh", "dm_glv_nuda_0.mmh",
                u"LeftElbow,LeftElbowTwist1,LeftElbowTwist2,LeftWrist,LeftThumbFinger,LeftIndexFinger2,"
                u"LeftIndexFinger1,LeftRingFinger,LeftIndexFinger,LeftMiddleFinger,LeftThumbFinger1,"
                u"LeftPinkFinger,LeftMiddleFinger1,LeftRingFinger1,LeftThumbFinger2,LeftMiddleFinger2,"
                u"LeftRingFinger2,LeftPinkFinger2,LeftPinkFinger1,RightElbow,RightElbowTwist1,"
                u"RightElbowTwist2,RightWrist,RightThumbFinger,RightIndexFinger2,RightIndexFinger1,"
                u"RightRingFinger,RightMiddleFinger,RightIndexFinger,RightThumbFinger1,RightPinkFinger,"
                u"RightMiddleFinger1,RightRingFinger1,RightThumbFinger2,RightMiddleFinger2,"
                u"RightRingFinger2,RightPinkFinger2,RightPinkFinger1" },
            { "qm_arm_nud_0.msh", "qm_arm_nuda_0.mmh",
                u"Chest,LowerBack,Pelvis,Chest1,LeftShoulder,RightShoulder,Chest2,LeftCollar,RightCollar,"
                u"LeftHip,LeftHipTwist1,LeftShoulderTwist1,RightHip,LeftShoulderTwist2,RightHipTwist1,"
                u"LeftElbow,LeftElbowTwist1,LeftElbowTwist2,LeftKnee,RightShoulderTwist1,"
                u"RightShoulderTwist2,RightElbow,RightElbowTwist1,RightElbowTwist2,RightKnee" },
            { "qm_boo_nud_0.msh", "qm_boo_nuda_0.mmh",
                u"RightKnee,RightAnkle,RightHip,RightHipTwist1,RightToe,LeftKnee,LeftAnkle,LeftHip,"
                u"LeftHipTwist1,LeftToe" },
            { "qm_glv_nud_0.msh", "qm_glv_nuda_0.mmh",
                u"RightElbow,RightElbowTwist1,RightElbowTwist2,RightWrist,RightThumbFinger,"
                u"RightIndexFinger2,RightIndexFinger1,RightIndexFinger,RightPinkFinger,RightRingFinger,"
                u"RightMiddleFinger,RightThumbFinger1,RightThumbFinger2,RightMiddleFinger1,"
                u"RightRingFinger1,RightPinkFinger1,RightMiddleFinger2,RightRingFinger2,RightPinkFinger2,"
                u"LeftElbow,LeftElbowTwist1,LeftElbowTwist2,LeftWrist,LeftThumbFinger,LeftIndexFinger2,"
                u"LeftIndexFinger1,LeftIndexFinger,LeftPinkFinger,LeftMiddleFinger,LeftRingFinger,"
                u"LeftThumbFinger1,LeftThumbFinger2,LeftMiddleFinger1,LeftRingFinger1,LeftPinkFinger1,"
                u"LeftMiddleFinger2,LeftRingFinger2,LeftPinkFinger2" },
        };

        const PcBody* FindPcBody(std::string_view meshFile)
        {
            for (const PcBody& body : kPcBodies)
                if (std::ranges::equal(body.mesh, meshFile,
                        [](char a, char b) { return tolower(uint8_t(a)) == tolower(uint8_t(b)); }))
                    return &body;
            return nullptr;
        }
    }

    bool HasSkeleton(const gff::File& model)
    {
        const auto* count = model.root.Find(kBoneCount);
        return count && count->U32();
    }

    std::u16string ModelMeshName(const gff::File& model)
    {
        return Text(model.root, kMeshName);
    }

    bool HasBonesOf(const gff::File& model, const gff::File& other)
    {
        std::set<std::u16string> bones;
        Walk(model.root, [&](const gff::Value& node) {
            if (const auto* index = node.Find(kBoneIndex); index && index->U32() != kNoBone)
                bones.insert(Name(node));
        });
        bool all = true;
        Walk(other.root, [&](const gff::Value& node) {
            if (const auto* index = node.Find(kBoneIndex); index && index->U32() != kNoBone)
                all = all && bones.contains(Name(node));
        });
        return all;
    }

    std::optional<std::string> PcBodyModel(std::string_view meshFile)
    {
        const PcBody* body = FindPcBody(meshFile);
        return body ? std::optional<std::string>(body->model) : std::nullopt;
    }

    std::optional<std::string> UsePcBodyPalette(gff::File& gameModel, std::string_view meshFile)
    {
        const PcBody* body = FindPcBody(meshFile);
        if (!body)
            return "the PC version's model of this mesh isn't known";
        std::map<std::u16string, uint32_t> bones;
        gff::Value* palette = nullptr;
        size_t palettes = 0;
        Walk(gameModel.root, [&](gff::Value& node) {
            if (const auto* index = node.Find(kBoneIndex); index && index->U32() != kNoBone)
                bones.emplace(Name(node), index->U32());
            if (auto* found = node.Find(kBonePalette))
            {
                palette = found;
                ++palettes;
            }
        });
        if (palettes != 1 || palette->items.empty() || palette->items.size() > kMaxBones)
            return "the game's copy of this model has unusable bone data";
        std::vector<gff::Value> items;
        for (size_t start = 0; start <= body->palette.size();)
        {
            size_t end = body->palette.find(u',', start);
            if (end == std::u16string_view::npos)
                end = body->palette.size();
            const std::u16string name(body->palette.substr(start, end - start));
            auto bone = bones.find(name);
            if (bone == bones.end())
                bone = bones.find(ConsoleFinger(name));
            if (bone == bones.end())
                return fmt::format("the game's copy of this model has no bone {}", Printable(name));
            // Same type as the game's own entries.
            items.push_back(palette->items.front());
            items.back().SetU32(bone->second);
            start = end + 1;
        }
        palette->items = std::move(items);
        return std::nullopt;
    }

    std::optional<std::string> ConvertSkeleton(gff::File& model, const gff::File& gameModel, bool distant)
    {
        const auto* sourceCount = model.root.Find(kBoneCount);
        const auto* targetCount = gameModel.root.Find(kBoneCount);
        if (!sourceCount || !sourceCount->U32())
            return std::nullopt; // A rigid model.
        if (sourceCount->U32() > kMaxBones)
            return "this model has too many bones";
        if (!targetCount || !targetCount->U32())
        {
            // Stray bones on a model the game keeps rigid do no harm if nothing is weighted to them.
            bool weighted = false;
            Walk(model.root, [&](const gff::Value& node) {
                const auto* palette = node.Find(kBonePalette);
                weighted |= palette && !palette->items.empty();
            });
            if (!weighted)
                return std::nullopt;
            return "the game's copy of this model has no skeleton to match";
        }

        std::map<std::u16string, uint32_t> targetBones;
        std::map<uint32_t, std::u16string> targetNames;
        bool invalid = false;
        Walk(gameModel.root, [&](const gff::Value& node) {
            if (const auto* index = node.Find(kBoneIndex); index && index->U32() != kNoBone)
            {
                const auto name = Name(node);
                invalid |= name.empty() || index->U32() >= targetCount->U32();
                const auto [it, added] = targetBones.emplace(name, index->U32());
                invalid |= !added && it->second != index->U32();
                const auto [named, fresh] = targetNames.emplace(index->U32(), name);
                invalid |= !fresh && named->second != name;
            }
        });
        if (invalid || targetBones.empty())
            return "the game's copy of this model has unusable bone data";

        std::map<uint32_t, uint32_t> paletteMap;
        std::map<uint32_t, std::u16string> sourceNames;
        std::map<uint32_t, uint32_t> parents;
        auto findParents = [&](auto&& self, const gff::Value& value, uint32_t parent) -> void {
            if (const auto* index = value.Find(kBoneIndex); index && index->U32() != kNoBone)
            {
                parents.emplace(index->U32(), parent);
                parent = index->U32();
            }
            for (const auto& field : value.fields)
                self(self, field.value, parent);
            for (const auto& item : value.items)
                self(self, item, parent);
        };
        findParents(findParents, model.root, kNoBone);
        Walk(model.root, [&](const gff::Value& node) {
            if (const auto* index = node.Find(kBoneIndex); index && index->U32() != kNoBone)
            {
                const auto name = Name(node);
                invalid |= name.empty() || index->U32() >= sourceCount->U32();
                const auto [named, fresh] = sourceNames.emplace(index->U32(), name);
                invalid |= !fresh && named->second != name;
            }
        });
        if (invalid)
            return "this model's bone data is invalid";
        for (const auto& [index, name] : sourceNames)
        {
            auto target = targetBones.find(name);
            if (target == targetBones.end())
                target = targetBones.find(ConsoleFinger(name));
            // The console's distant rig also removes facial, finger and foot
            // joints. Use the nearest retained ancestor for those influences.
            uint32_t parent = parents.at(index);
            while (distant && target == targetBones.end() && parent != kNoBone)
            {
                const auto ancestor = sourceNames.find(parent);
                if (ancestor == sourceNames.end())
                    break;
                target = targetBones.find(ancestor->second);
                parent = parents.at(parent);
            }
            if (target != targetBones.end())
                paletteMap.emplace(index, target->second);
        }
        // Validate everything before changing it: a partial remap must never be written.
        std::string unmatched;
        Walk(model.root, [&](const gff::Value& node) {
            if (const auto* palette = node.Find(kBonePalette))
                for (const auto& bone : palette->items)
                    if (!invalid && !paletteMap.contains(bone.U32()))
                    {
                        invalid = true;
                        const auto name = sourceNames.find(bone.U32());
                        unmatched = name != sourceNames.end() ? Printable(name->second) : fmt::format("number {}", bone.U32());
                    }
        });
        if (invalid)
            return fmt::format("its bone {} has no Xbox 360 bone to match", unmatched);

        Walk(model.root, [&](gff::Value& node) {
            if (auto* index = node.Find(kBoneIndex); index && index->U32() != kNoBone)
            {
                // Bones the console rig omits remain as unindexed transform nodes; giving
                // omitted fingers their middle-finger aliases would duplicate skeleton indices.
                const auto target = targetBones.find(Name(node));
                index->SetU32(target == targetBones.end() ? kNoBone : target->second);
            }
            if (auto* palette = node.Find(kBonePalette))
                for (auto& bone : palette->items)
                    bone.SetU32(paletteMap.at(bone.U32()));
        });
        model.root.At(kBoneCount).SetU32(targetCount->U32());
        return std::nullopt;
    }

    std::optional<std::string> UseGameMeshPalettes(gff::File& model, const gff::File& meshModel)
    {
        std::map<std::u16string, const gff::Value*> gamePalettes;
        Walk(meshModel.root, [&](const gff::Value& node) {
            if (const auto* palette = node.Find(kBonePalette))
                gamePalettes.emplace(Name(node), palette);
        });
        // Checked before anything changes.
        std::optional<std::string> error;
        Walk(model.root, [&](const gff::Value& node) {
            const auto* palette = node.Find(kBonePalette);
            if (!palette || error)
                return;
            const auto game = gamePalettes.find(Name(node));
            if (game == gamePalettes.end())
            {
                error = fmt::format("its mesh is the game's, whose model has no part {}", Printable(Name(node)));
                return;
            }
            std::multiset<uint32_t> own, theirs;
            for (const auto& bone : palette->items)
                own.insert(bone.U32());
            for (const auto& bone : game->second->items)
                theirs.insert(bone.U32());
            if (own != theirs)
                error = fmt::format("its mesh is the game's, but its part {} uses other bones than the game's model of "
                                    "that mesh", Printable(Name(node)));
        });
        if (error)
            return error;
        Walk(model.root, [&](gff::Value& node) {
            if (auto* palette = node.Find(kBonePalette))
            {
                const gff::Value& game = *gamePalettes.at(Name(node));
                // The model's own palette entries, reordered to the game's order.
                for (size_t i = 0; i < palette->items.size(); ++i)
                    palette->items[i].SetU32(game.items[i].U32());
            }
        });
        return std::nullopt;
    }
}
