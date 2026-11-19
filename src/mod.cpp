#include "JSystem/J3DGraphBase/J3DDrawBuffer.h"
#include "d/d_com_inf_game.h"

#include "mod.hpp"
#include "ui.hpp"

#include <numbers>
#include <unordered_set>

#include "bones.hpp"
#include "helpers/buffer.hpp"
#include "helpers/math.hpp"
#include "helpers/color.hpp"
#include "render.hpp"
#include "scene.hpp"

#include "mods/service.hpp"
#include "mods/svc/actor.hpp"
#include "mods/svc/camera.h"
#include "mods/svc/hook.h"
#include "mods/svc/hook.hpp"
#include "mods/svc/log.hpp"

#include <d/actor/d_a_alink.h>
#include <d/actor/d_a_demo00.h>

#include "config.hpp"
#include "debug_imgui.hpp"
#include "helpers/result.hpp"
#include "scene_cache.hpp"
#include "task_thread.hpp"

DEFINE_HOOK(&daAlink_c::basicModelDraw, LinkBasicModelDraw);
DEFINE_HOOK(&daAlink_c::modelDraw, LinkDraw);
DEFINE_HOOK(&daAlink_c::createHeap, LinkCreateHeap);
DEFINE_HOOK(&daAlink_c::setDrawHand, LinkSetDrawHand);

DEFINE_HOOK(&daDemo00_c::draw, DemoDraw);

using namespace mods::actor;
using namespace std::string_view_literals;
using namespace std::string_literals;
using namespace slugcat::vrm::scene;
using slugcat::vrm::helpers::checkResult;

namespace slugcat::vrm {

std::vector<ActorGltf*> gAllActors;

namespace {

struct RotationPair {
    glm::quat local = glm::identity<glm::quat>();
    glm::quat global = glm::identity<glm::quat>();
};

glm::quat getRotationFromTransformInfo(J3DTransformInfo const& transformInfo) {
    Quaternion q;
    JMAEulerToQuat(
        transformInfo.mRotation.x, transformInfo.mRotation.y, transformInfo.mRotation.z, &q);

    return glm::quat(q.w, q.x, q.y, q.z);
}

void getRestLocalRotationsRecursive(std::vector<RotationPair>& rotations,
    std::unordered_set<u16> const& mappedJoints, glm::quat const& currentRotation,
    glm::quat const& mergeRotation, J3DJoint* joint) {
    if (!joint) {
        return;
    }

    auto localRot = getRotationFromTransformInfo(joint->getTransformInfo());
    auto const newCurrent = currentRotation * localRot;
    auto newMergeRot = glm::identity<glm::quat>();

    localRot = mergeRotation * localRot;

    if (!mappedJoints.contains(joint->getJntNo())) {
        newMergeRot = localRot;
    }

    rotations.at(joint->getJntNo()) = {localRot, newCurrent};

    getRestLocalRotationsRecursive(rotations, mappedJoints, newCurrent, newMergeRot, joint->getChild());

    // Tail call 🙏
    getRestLocalRotationsRecursive(rotations, mappedJoints, currentRotation, mergeRotation, joint->getYounger());
}

std::vector<RotationPair> getRestRotations(
    std::unordered_set<u16> const& mappedJoints, J3DModelData* modelData) {
    std::vector<RotationPair> rotations;
    rotations.resize(modelData->getJointNum());

    getRestLocalRotationsRecursive(rotations, mappedJoints, glm::identity<glm::quat>(),
        glm::identity<glm::quat>(), modelData->getJointTree().getRootNode());

    return rotations;
}

void getLocalRotationsRecursive(std::vector<glm::quat>& rotations, std::unordered_set<u16> const& mappedJoints, J3DModel* model,
    glm::mat4 const& parentMtx, glm::quat const& mergeRotation, J3DJoint* joint) {
    if (!joint) {
        return;
    }

    auto const anmMtxP = model->getAnmMtx(joint->getJntNo());
    auto const anmMtx = matrix::fromDolphinMtx(anmMtxP);

    auto const localMtx = glm::inverse(parentMtx) * anmMtx;

    auto [translation, rotation, scale] = matrix::decompose(localMtx);

    auto newMergeRot = glm::identity<glm::quat>();
    rotation = mergeRotation * rotation;

    if (!mappedJoints.contains(joint->getJntNo())) {
        newMergeRot = rotation;
    }

    rotations.at(joint->getJntNo()) = rotation;

    getLocalRotationsRecursive(rotations, mappedJoints, model, anmMtx, newMergeRot, joint->getChild());

    // Tail call 🙏
    getLocalRotationsRecursive(rotations, mappedJoints, model, parentMtx, mergeRotation, joint->getYounger());
}

std::vector<glm::quat> getLocalRotations(std::unordered_set<u16> const& mappedJoints, J3DModel* model) {
    std::vector<glm::quat> rotations;
    rotations.resize(model->mModelData->getJointNum());

    auto const baseMtx = matrix::fromDolphinMtx(model->getBaseTRMtx());

    getLocalRotationsRecursive(
        rotations, mappedJoints, model, baseMtx, glm::identity<glm::quat>(), model->mModelData->getJointTree().getRootNode());

    return rotations;
}

void applyLinkPose(Scene& scene) {
    if (!modelToSwap) {
        return;
    }

    auto const localRotations = getLocalRotations(scene.mappedLinkJoints, modelToSwap);
    auto const restRotations = getRestRotations(scene.mappedLinkJoints, modelToSwap->getModelData());

    for (const auto& [humanoidBone, linkJoint] : bones::vrmBonesToLinkJoints) {
        auto const foundEnt = scene.humanoidBones.find(humanoidBone);
        if (foundEnt == scene.humanoidBones.end()) {
            continue;
        }

        auto const& localRotJoint = localRotations.at(linkJoint);
        auto const& restRotJoint = restRotations.at(linkJoint);

        auto& entity = scene.get_entity(foundEnt->second);

        auto poseNormalized = restRotJoint.global * glm::inverse(restRotJoint.local) *
                              localRotJoint * glm::inverse(restRotJoint.global);

        entity.rotation = entity.referenceRotation * glm::inverse(entity.globalReferenceRotation) *
                          poseNormalized * entity.globalReferenceRotation;
    }
}

void applyLinkRootTranslation(Scene& scene, glm::mat4 const& replacementBaseMtx) {
    if (!modelToSwap) {
        return;
    }

    auto const baseMtx = matrix::fromDolphinMtx(modelToSwap->getBaseTRMtx());
    auto const rootMtx = matrix::fromDolphinMtx(modelToSwap->getAnmMtx(0));
    auto const dataOffset = modelToSwap->getModelData()
                                ->getJointTree()
                                .getJointNodePointer(0)
                                ->getTransformInfo()
                                .mTranslate;

    auto const restTranslatedMtx = baseMtx * glm::translate(helpers::vec(dataOffset));

    auto rootLocal = glm::inverse(restTranslatedMtx) * rootMtx;
    auto [offset, _rotation, _scale] = matrix::decompose(rootLocal);

    auto const rootFound = scene.humanoidBones.find(bones::vrm::kBoneModRoot);
    if (rootFound == scene.humanoidBones.end()) {
        return;
    }

    auto [_replTrans, _replRot, _replScale] = matrix::decompose(replacementBaseMtx);

    auto& rootEnt = scene.get_entity(rootFound->second);
    auto parentGlobal = calcParentGlobalTransform(scene, rootEnt);
    auto relRootOffset = glm::xyz(glm::inverse(parentGlobal) * glm::vec4(offset / _replScale, 1));
    rootEnt.translation = rootEnt.referenceTranslation + relRootOffset;
}

void applyFirstPersonMode(daAlink_c const& link, Scene& scene) {
    for (const auto& [humanoidBone, linkJoint] : bones::vrmBonesToLinkJoints) {
        auto const foundEnt = scene.humanoidBones.find(humanoidBone);
        if (foundEnt == scene.humanoidBones.end()) {
            continue;
        }

        if (humanoidBone == bones::vrm::kBoneNeck) {
            auto& entity = scene.get_entity(foundEnt->second);
            if (dComIfGp_checkCameraAttentionStatus(link.field_0x317c, 0x20)) {
                entity.scale = {0.001f, 0.001f, 0.001f};
            } else {
                entity.scale = entity.originalScale;
            }
        }

        if (humanoidBone == bones::vrm::kBoneLeftFoot || humanoidBone == bones::vrm::kBoneRightFoot) {
            auto& entity = scene.get_entity(foundEnt->second);
            if (link.checkEquipHeavyBoots()) {
                entity.scale = {0.001f, 0.001f, 0.001f};
            } else {
                entity.scale = entity.originalScale;
            }
        }
    }
}

void applyTransformsRecursive(Scene& scene, EntityId entity_id, glm::mat4 const& transform) {
    auto& entity = scene.get_entity(entity_id);
    entity.localXform = calcLocalTransform(entity);
    entity.globalXform = transform * entity.localXform;

    for (auto child : entity.children) {
        applyTransformsRecursive(scene, child, entity.globalXform);
    }
}

void recordMatricesForInterp(ActorGltf& actor) {
    auto const& scene = *actor.scene;
    auto& dstMatrices = actor.packet.entityMatrices;

    dstMatrices.resize(scene.entities.size());

    for (size_t i = 0; i < scene.entities.size(); i++) {
        auto const& entity = scene.get_entity(i);
        matrix::toInterpMatrix(entity.globalXform, dstMatrices[i]);
    }
}

void calcShading(ActorGltf* actor_gltf, render::UniformGXShading& shading, daAlink_c const& link) {
    shading = {};

    J3DMaterial* mat = nullptr;
    if (!link.checkNoResetFlg2(link.FLG2_UNK_80000)) {
        if (link.checkZoraWearAbility()) {
            mat = link.field_0x064C->getMaterialNodePointer(0);
        } else if (link.checkMagicArmorWearAbility()) {
            mat = link.field_0x064C->getMaterialNodePointer(8);
        } else if (link.checkCasualWearFlg()) {
            mat = link.field_0x064C->getMaterialNodePointer(7);
        } else {
            mat = link.field_0x064C->getMaterialNodePointer(17);
        }
    }

    if (!mat) {
        return;
    }

    shading.lighting.ambientColor = helpers::convertColor(link.tevStr.AmbCol);
    shading.color1 = helpers::convertColor(*mat->getTevColor(1));

    int64_t scalePercent = config::cVarVrmBrightness.get().value();
    auto const scale = static_cast<float>(scalePercent) / static_cast<float>(config::kPercentValueBase);
    for (const auto & tg3Material : actor_gltf->scene->materials) {
        tg3Material->color = glm::vec4(scale, scale, scale, 1.0f);
    }

    // The game does all rendering with world-space being centered at view-space.
    // This is irrelevant to most of our rendering, but it means that light positions are relative.
    // Undo this transformation here.
    auto const viewInv = glm::inverse(matrix::fromDolphinMtx(j3dSys.getViewMtx()));

    J3DLightObj const* lights[] = {
        &link.tevStr.mLightObj,
        nullptr,
        &link.tevStr.mLights[0],
        &link.tevStr.mLights[1],
        &link.tevStr.mLights[2],
        &link.tevStr.mLights[3],
        &link.tevStr.mLights[4],
        &link.tevStr.mLights[5],
    };

    u32 activeLights = 0xFF;
    for (u32 i = 0; i < render::GXMaxLights; i++) {
        auto const lightPtr = lights[i];
        if (!lightPtr) {
            activeLights &= ~(1 << i);
            continue;
        }

        auto const& light = lightPtr->mInfo;

        auto lightPos = helpers::vec(light.mLightPosition);
        auto newLightPos = viewInv * glm::vec4(lightPos, 1.0);

        shading.lighting.lights[i] = {
            .position = xyz(newLightPos),
            .direction = helpers::vec(light.mLightDirection),
            .color = helpers::convertColor(light.mColor),
            .cos_att = helpers::vec(light.mCosAtten),
            .dist_att = helpers::vec(light.mDistAtten),
        };
    }

    shading.lighting.activeLights = activeLights;
}

bool should_draw_actor() {
    daAlink_c* link = daAlink_getAlinkActorClass();
    if (!link) {
        return false;
    }


    return !link->checkStatusWindowDraw() && !link->checkPlayerNoDraw() && !link->checkWolf() && link->mClothesChangeWaitTimer == 0;
}

bool shouldRenderLink() {
    return config::cVarRenderLink.get().value();
}

HookAction on_set_draw_hand_pre(ModContext*, void* args, void*, void*) {
    if (!gAllActors.empty() && gAllActors[0]) {
        daAlink_c*& link = mods::arg_ref<daAlink_c*>(args, 0);
        gAllActors[0]->packet.shading.kColor0 = helpers::convertColor(link->tevStr.TevKColor);
    }
    return HOOK_CONTINUE;
}

HookAction on_link_draw_pre(ModContext*, void* args, void*, void*) {
    if (shouldRenderLink()) {
        return HOOK_CONTINUE;
    }

    daAlink_c* link = daAlink_getAlinkActorClass();
    if (!should_draw_actor()) {
        return HOOK_CONTINUE;
    }

    J3DModel* i_model = mods::arg<J3DModel*>(args, 1);
    if (i_model == link->mpLinkModel || i_model == link->mpLinkHatModel ||
        i_model == link->mpLinkHandModel || i_model == link->mpLinkFaceModel ||
        i_model == link->mpDemoFCBlendModel || i_model == link->mpDemoFCTongueModel ||
        i_model == link->mpDemoHLTmpModel || i_model == link->mpDemoHRTmpModel)
    {
        modelToSwap = link->mpLinkModel;
        return HOOK_SKIP_ORIGINAL;
    }

    return HOOK_CONTINUE;
}

HookAction on_demo_draw_pre(ModContext*, void* args, void*, void*) {
    if (shouldRenderLink()) {
        return HOOK_CONTINUE;
    }

    if (!should_draw_actor()) {
        return HOOK_CONTINUE;
    }

    daDemo00_c*& demo = mods::arg_ref<daDemo00_c*>(args, 0);

    if (demo->mModel.field_0x5d4) {
        J3DModelData* modelData = demo->mModel.field_0x5d4->getModelData();
        for (int i = 0; i < modelData->getMaterialNum(); i++) {
            if (strcmp(modelData->getMaterialNodePointer(i)->mMaterialName, "bl_upbody_m") == 0) {
                modelToSwap = demo->mModel.field_0x5d4;
                for (int i = 0; i < modelData->getMaterialNum(); i++) {
                    modelData->getMaterialNodePointer(i)->getShape()->hide();
                }
                return HOOK_CONTINUE;
            }

            if (std::strncmp(modelData->getMaterialNodePointer(i)->mMaterialName, "al",
                    std::strlen("al")) == 0 ||
                std::strncmp(modelData->getMaterialNodePointer(i)->mMaterialName, "Blink",
                    std::strlen("Blink")) == 0)
            {
                for (int i = 0; i < modelData->getMaterialNum(); i++) {
                    modelData->getMaterialNodePointer(i)->getShape()->hide();
                }
                return HOOK_CONTINUE;
            }
        }
    }

    return HOOK_CONTINUE;
}

}  // namespace

HookAction link_create_heap(ModContext*, void* args, void*, void*) {
    fopAcM_Create(ActorGltf::sProcName, 0, 0);
    return HOOK_CONTINUE;
}

cPhs_Step ActorGltf::Create() {
    auto buf = config::cVarVrmPathHandle.get().value();

    auto loadedScene = scene_cache::load(buf);
    if (!loadedScene.has_value()) {
        return cPhs_ERROR_e;
    }

    if (loadedScene.value() == nullptr) {
        return cPhs_LOADING_e;
    }

    auto new_scene = std::make_shared<Scene>(loadedScene.value()->clone());

    packet.scene = loadedScene.value();
    scene = std::move(loadedScene.value());

    gAllActors.push_back(this);

    fopAcM_setStageLayer(this);

    return cPhs_COMPLEATE_e;
}

int ActorGltf::Delete() {
    modelToSwap = nullptr;
    this->~ActorGltf();
    return 1;
}

int ActorGltf::IsDelete() {
    return 1;
}

constexpr float kModelScaleFactor = 150;

int ActorGltf::Execute() {
    daAlink_c* link = daAlink_getAlinkActorClass();

    if (!link || !should_draw_actor() || !modelToSwap) {
        return 0;
    }

    mDoMtx_stack_c::copy(modelToSwap->getBaseTRMtx());

    int64_t scalePercent = config::cVarVrmScale.get().value();
    auto const scale = kModelScaleFactor * scalePercent / static_cast<float>(config::kPercentValueBase);
    mDoMtx_stack_c::scaleM(scale, scale, scale);

    auto const baseMtx = matrix::fromDolphinMtx(mDoMtx_stack_c::get());

    applyLinkPose(*scene);
    applyLinkRootTranslation(*scene, baseMtx);
    applyFirstPersonMode(*link, *scene);

    applyTransformsRecursive(*scene, scene->root, baseMtx);
    recordMatricesForInterp(*this);

    return 1;
}

int ActorGltf::Draw() {
    daAlink_c* link = daAlink_getAlinkActorClass();
    if (!link || !should_draw_actor() || !modelToSwap) {
        return 0;
    }

    calcShading(this, packet.shading, *link);

    dComIfGd_getOpaList()->entryImm(&packet, 0);

    return 1;
}

ActorGltf::~ActorGltf() {
    auto const pos = std::ranges::find(gAllActors, this);
    if (pos != gAllActors.end()) {
        gAllActors.erase(pos);
    }
}

s16 ActorGltf::sProcName = -1;
ActorHandle ActorGltf::sActorHandle = -1;
ActorProfileDesc const ActorGltf::sProfile = FillInfo<ActorGltf>({
    .name = ACTOR_GLTF_NAME,
    .priority_group = 11,
    .draw_priority = fpcDwPi_OBJ_LBOX_e,
    .status = fopAcStts_UNK_0x40000_e | fopAcStts_NOPAUSE_e,
    .group = fopAc_ACTOR_e,
    .cull_type = fopAc_CULLBOX_CUSTOM_e,
});

ModResult modInit() {
    debug_imgui::init();
    render::init();
    config::init();
    ui::init();
    task_thread::init();

    mods::hook::add_pre<LinkCreateHeap>(link_create_heap);
    mods::hook::add_pre<LinkBasicModelDraw>(on_link_draw_pre);
    mods::hook::add_pre<LinkDraw>(on_link_draw_pre);
    mods::hook::add_pre<LinkSetDrawHand>(on_set_draw_hand_pre);
    mods::hook::add_pre<DemoDraw>(on_demo_draw_pre);

    if (svc_actor->register_actor(mod_ctx, &ActorGltf::sProfile, &ActorGltf::sProcName,
            &ActorGltf::sActorHandle) != MOD_OK)
    {
        mods::log::error("Failed to register actor wrock!");
        return MOD_ERROR;
    }

    mods::log::info("Actor ID: {}", ActorGltf::sProcName);

    return MOD_OK;
}

ModResult modShutdown() {
    task_thread::shutdown();
    config::shutdown();

    return MOD_OK;
}

}  // namespace slugcat::vrm

extern "C" {
MOD_EXPORT ModResult mod_initialize(ModError*) {
    return slugcat::vrm::modInit();
}

MOD_EXPORT ModResult mod_update(ModError*) {
    return MOD_OK;
}

MOD_EXPORT ModResult mod_shutdown(ModError*) {
    return slugcat::vrm::modShutdown();
}
}
