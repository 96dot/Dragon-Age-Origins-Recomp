#include "stdafx.h"
#include "mods/convert/mesh.h"
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace dao::mods;

static void Check(bool pass, const char* message)
{
    if (!pass) throw std::runtime_error(message);
}

static gff::Value Number(uint32_t number)
{
    gff::Value v;
    v.type = gff::kU32;
    v.SetU32(number);
    return v;
}

static gff::File Rig(bool pc)
{
    gff::File file;
    file.root.kind = gff::Value::Kind::Struct;
    file.root.At(6256) = Number(pc ? 5 : 3);
    gff::Value nodes;
    nodes.kind = gff::Value::Kind::List;
    auto bone = [&](const char16_t* name, uint32_t index) {
        gff::Value node;
        node.kind = gff::Value::Kind::Struct;
        node.At(6000).kind = gff::Value::Kind::String;
        node.At(6000).text = name;
        node.At(6000).text.push_back(0);
        node.At(6254) = Number(index);
        nodes.items.push_back(std::move(node));
    };
    bone(u"LeftWrist", pc ? 4 : 2);
    bone(u"LeftMiddleFinger", pc ? 3 : 0);
    bone(u"LeftMiddleFinger1", 1);
    if (pc)
    {
        bone(u"LeftRingFinger", 0);
        bone(u"LeftPinkFinger1", 2);
    }
    gff::Value mesh;
    mesh.kind = gff::Value::Kind::Struct;
    mesh.At(6255).kind = gff::Value::Kind::List;
    for (uint32_t i : {4, 0, 2, 3, 1})
        mesh.At(6255).items.push_back(Number(i));
    nodes.items.push_back(std::move(mesh));
    file.root.At(6999) = std::move(nodes);
    return file;
}

// A console model with these bones (numbered in this order) and one skinned mesh.
static gff::File ConsoleBody(std::initializer_list<const char16_t*> names)
{
    gff::File file;
    file.root.kind = gff::Value::Kind::Struct;
    file.root.At(6256) = Number(uint32_t(names.size()));
    gff::Value nodes;
    nodes.kind = gff::Value::Kind::List;
    uint32_t index = 0;
    for (const char16_t* name : names)
    {
        gff::Value node;
        node.kind = gff::Value::Kind::Struct;
        node.At(6000).kind = gff::Value::Kind::String;
        node.At(6000).text = name;
        node.At(6254) = Number(index++);
        nodes.items.push_back(std::move(node));
    }
    gff::Value mesh;
    mesh.kind = gff::Value::Kind::Struct;
    mesh.At(6255).kind = gff::Value::Kind::List;
    mesh.At(6255).items.push_back(Number(0));
    nodes.items.push_back(std::move(mesh));
    file.root.At(6999) = std::move(nodes);
    return file;
}

static gff::File Load(const char* path)
{
    std::ifstream stream(path, std::ios::binary);
    std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(stream), {}};
    auto file = gff::Read(bytes);
    Check(bool(file), "could not read input GFF");
    return std::move(*file);
}

int main(int argc, char** argv)
{
    try
    {
        if (argc == 3)
        {
            auto pc = Load(argv[1]);
            const auto xbox = Load(argv[2]);
            const auto error = convert::ConvertSkeleton(pc, xbox);
            if (error) throw std::runtime_error(*error);
            Check(pc.root.At(6256).U32() == xbox.root.Find(6256)->U32(), "bone count differs");
            std::cout << "PASS " << argv[1] << '\n';
            return 0;
        }
        const auto xbox = Rig(false);
        auto pc = Rig(true);
        Check(!convert::ConvertSkeleton(pc, xbox), "valid skeleton rejected");
        Check(pc.root.At(6256).U32() == 3, "wrong bone count");
        auto& nodes = pc.root.At(6999).items;
        Check(nodes[0].At(6254).U32() == 2, "wrist not remapped");
        Check(nodes[1].At(6254).U32() == 0, "middle finger not remapped");
        Check(nodes[3].At(6254).U32() == ~0u && nodes[4].At(6254).U32() == ~0u, "omitted fingers indexed twice");
        const auto& palette = nodes.back().At(6255).items;
        const uint32_t expected[] = {2, 0, 1, 0, 1};
        for (size_t i = 0; i < palette.size(); ++i)
            Check(palette[i].U32() == expected[i], "palette order changed or mapping wrong");

        pc = Rig(true);
        pc.root.At(6999).items.back().At(6255).items[0].SetU32(1000);
        Check(bool(convert::ConvertSkeleton(pc, xbox)), "invalid palette accepted");
        Check(pc.root.At(6256).U32() == 5 && pc.root.At(6999).items[0].At(6254).U32() == 4,
            "failed conversion partially changed skeleton");

        pc = Rig(true);
        pc.root.At(6999).items[3].At(6000).text = u"UnknownBone";
        Check(bool(convert::ConvertSkeleton(pc, xbox)), "unknown weighted bone accepted");

        pc = Rig(true);
        auto invalid = Rig(false);
        invalid.root.At(6999).items[0].At(6254).SetU32(99);
        Check(bool(convert::ConvertSkeleton(pc, invalid)), "invalid target index accepted");

        pc = Rig(true);
        auto noSkeleton = Rig(false);
        noSkeleton.root.At(6256).SetU32(0);
        Check(bool(convert::ConvertSkeleton(pc, noSkeleton)), "missing target skeleton accepted");
        pc.root.At(6256).SetU32(0);
        Check(!convert::ConvertSkeleton(pc, noSkeleton), "rigid model rejected");

        // Stray bones on a model the game keeps rigid: nothing weighted, nothing changed.
        pc = Rig(true);
        pc.root.At(6999).items.back().At(6255).items.clear();
        Check(!convert::ConvertSkeleton(pc, noSkeleton), "unweighted bones on a rigid game model rejected");
        Check(pc.root.At(6256).U32() == 5 && pc.root.At(6999).items[0].At(6254).U32() == 4, "rigid game model's bones changed");

        // New models take a game body's numbers only with every bone of its rig.
        pc = Rig(true);
        Check(convert::HasBonesOf(pc, xbox), "full rig not recognized");
        Check(!convert::HasBonesOf(xbox, pc), "partial rig taken for a full one");

        pc = Rig(true);
        pc.root.At(6256).SetU32(5000);
        Check(bool(convert::ConvertSkeleton(pc, xbox)), "absurd bone count accepted");

        auto detailed = Rig(true);
        auto reduced = Rig(false);
        auto& detailedNodes = detailed.root.At(6999).items;
        auto wrist = detailedNodes[0];
        wrist.At(6254).SetU32(0);
        auto finger = detailedNodes[1];
        finger.At(6254).SetU32(1);
        wrist.At(6999).kind = gff::Value::Kind::List;
        wrist.At(6999).items.push_back(finger);
        auto mesh = detailedNodes.back();
        mesh.At(6255).items = {Number(1)};
        detailedNodes = {wrist, mesh};
        detailed.root.At(6256).SetU32(2);
        wrist.At(6999).items.clear();
        reduced.root.At(6999).items = {wrist};
        reduced.root.At(6256).SetU32(1);
        Check(bool(convert::ConvertSkeleton(detailed, reduced)), "detail conversion silently lost a weighted joint");
        Check(!convert::ConvertSkeleton(detailed, reduced, true), "distant ancestor mapping rejected");
        Check(detailed.root.At(6999).items.back().At(6255).items[0].U32() == 0, "distant finger not folded into wrist");
        // A body mesh without its PC model: the game's model takes the PC palette order.
        Check(convert::PcBodyModel("HM_BOO_NUD_0.MSH") == "hm_boo_nuda_0.mmh", "body mesh's model not found");
        Check(!convert::PcBodyModel("hm_boo_nud_2.msh") && !convert::PcBodyModel("hm_arm_nuda_0.mmh"),
            "a model made for a mesh that isn't a full-detail nude body");
        auto body = ConsoleBody({u"LeftToe", u"LeftAnkle", u"LeftHipTwist1", u"LeftHip", u"LeftKnee", u"RightToe",
            u"RightAnkle", u"RightHipTwist1", u"RightHip", u"RightKnee"});
        Check(!convert::UsePcBodyPalette(body, "hm_boo_nud_0.msh"), "body palette rejected");
        const auto& bodyPalette = body.root.At(6999).items.back().At(6255).items;
        const uint32_t pcOrder[] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
        Check(bodyPalette.size() == std::size(pcOrder), "body palette has the wrong size");
        for (size_t i = 0; i < bodyPalette.size(); ++i)
            Check(bodyPalette[i].U32() == pcOrder[i], "body palette not in the PC order");
        Check(body.root.At(6999).items[0].At(6254).U32() == 0, "body model's bone numbers changed");
        auto converted = body;
        Check(!convert::ConvertSkeleton(converted, body), "made body model doesn't convert");
        for (size_t i = 0; i < bodyPalette.size(); ++i)
            Check(converted.root.At(6999).items.back().At(6255).items[i].U32() == pcOrder[i],
                "made body model changed by conversion");
        auto missing = ConsoleBody({u"LeftToe", u"LeftAnkle"});
        Check(bool(convert::UsePcBodyPalette(missing, "hm_boo_nud_0.msh")), "body model missing bones accepted");
        auto twoMeshes = ConsoleBody({u"LeftToe"});
        twoMeshes.root.At(6999).items.push_back(twoMeshes.root.At(6999).items.back());
        Check(bool(convert::UsePcBodyPalette(twoMeshes, "hm_boo_nud_0.msh")), "body model with two meshes accepted");
        Check(bool(convert::UsePcBodyPalette(body, "c_wolf_0.msh")), "unknown mesh accepted");

        // A model drawing the game's own mesh takes the palette order of the game's model of it.
        auto WithPalette = [](std::initializer_list<uint32_t> bones) {
            auto file = ConsoleBody({u"LeftToe", u"LeftAnkle", u"LeftKnee"});
            auto& palette = file.root.At(6999).items.back().At(6255).items;
            palette.clear();
            for (uint32_t bone : bones)
                palette.push_back(Number(bone));
            return file;
        };
        auto headModel = WithPalette({0, 1, 2});
        Check(!convert::UseGameMeshPalettes(headModel, WithPalette({2, 0, 1})), "game mesh palette rejected");
        const auto& headPalette = headModel.root.At(6999).items.back().At(6255).items;
        Check(headPalette[0].U32() == 2 && headPalette[1].U32() == 0 && headPalette[2].U32() == 1,
            "palette not in the game mesh's order");
        auto otherBones = WithPalette({0, 1, 2});
        Check(bool(convert::UseGameMeshPalettes(otherBones, WithPalette({0, 1, 1}))), "palette with other bones accepted");
        Check(otherBones.root.At(6999).items.back().At(6255).items[2].U32() == 2, "failed palette order changed the model");
        auto namedPart = WithPalette({0, 1, 2});
        namedPart.root.At(6999).items.back().At(6000).kind = gff::Value::Kind::String;
        namedPart.root.At(6999).items.back().At(6000).text = u"Hair";
        Check(bool(convert::UseGameMeshPalettes(namedPart, WithPalette({0, 1, 2}))), "part missing from the game's model accepted");

        std::cout << "PASS skeleton remapping, omitted fingers, reduced rigs, unknown bones, invalid inputs, bone limit, atomic failure, rigid models, PC palette order of the game's nude body models, game mesh palette order\n";
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
