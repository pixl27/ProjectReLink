// Emit the production fallback epilogues in minimal shader modules for spirv-val.
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../eden/shader_recompiler/backend/spirv/emit_spirv_mesh.cpp"

namespace Shader::Backend::SPIRV {

void VectorTypes::Define(Sirit::Module& module, Id base_type, std::string_view name) {
    defs[0] = module.Name(base_type, name);
    for (size_t size = 2; size <= 4; ++size) {
        const std::string vector_name{std::string{name} + "x" + std::to_string(size)};
        defs[size - 1] = module.Name(module.TypeVector(base_type, static_cast<u32>(size)), vector_name);
    }
}

EmitContext::EmitContext(const Profile& profile_, const RuntimeInfo& runtime_info_,
                         IR::Program& program, Bindings&)
    : Sirit::Module(profile_.supported_spirv), profile{profile_}, runtime_info{runtime_info_}, stage{program.stage} {
    void_id = TypeVoid();
    U1 = TypeBool();
    U64 = TypeInt(64, false);
    U32.Define(*this, TypeInt(32, false), "u32");
    F32.Define(*this, TypeFloat(32), "f32");
    u32_zero_value = Const(0U);
    f32_zero_value = Const(0.0F);
    output_f32 = TypePointer(spv::StorageClass::Output, F32[1]);
}

EmitContext::~EmitContext() = default;

Id EmitContext::MeshFallbackBase() {
    const Id pointer_type{TypePointer(spv::StorageClass::PushConstant, U32[1])};
    return OpLoad(U32[1], OpAccessChain(pointer_type, rescaling_push_constants,
                                        Const(mesh_fallback_base_member_index)));
}

Id EmitContext::MeshFallbackWord(Id address) {
    if (!Sirit::ValidId(mesh_fallback_word_ptr)) {
        const Id block{TypeStruct(U32[1])};
        Decorate(block, spv::Decoration::Block);
        MemberDecorate(block, 0, spv::Decoration::Offset, 0U);
        mesh_fallback_word_ptr = TypePointer(spv::StorageClass::PhysicalStorageBuffer, block);
    }
    const Id pointer_type{TypePointer(spv::StorageClass::PhysicalStorageBuffer, U32[1])};
    return OpAccessChain(pointer_type, OpConvertUToPtr(mesh_fallback_word_ptr, address), Const(0U));
}

namespace {

Id AddVariable(EmitContext& ctx, spv::StorageClass storage, Id type) {
    return ctx.AddGlobalVariable(ctx.TypePointer(storage, type), storage);
}

Id AddInput(EmitContext& ctx, Id type, spv::BuiltIn builtin) {
    const Id variable{AddVariable(ctx, spv::StorageClass::Input, type)};
    ctx.Decorate(variable, spv::Decoration::BuiltIn, builtin);
    ctx.interfaces.push_back(variable);
    return variable;
}

Id AddWorkgroup(EmitContext& ctx, Id type) {
    const Id variable{AddVariable(ctx, spv::StorageClass::Workgroup, type)};
    ctx.interfaces.push_back(variable);
    return variable;
}

Id AddWorkgroupArray(EmitContext& ctx, u32 count) {
    return AddWorkgroup(ctx, ctx.TypeArray(ctx.U32[1], ctx.Const(count)));
}

void ConfigureContext(EmitContext& ctx) {
    ctx.AddCapability(spv::Capability::Shader);
    ctx.AddCapability(spv::Capability::Int64);
    ctx.AddCapability(spv::Capability::PhysicalStorageBufferAddresses);
    ctx.AddExtension("SPV_KHR_physical_storage_buffer");
    ctx.SetMemoryModel(spv::AddressingModel::PhysicalStorageBuffer64, spv::MemoryModel::GLSL450);

    ctx.mesh_fallback_payload_member_index = 0;
    ctx.mesh_fallback_records_member_index = 1;
    const Id push_block{ctx.TypeStruct(ctx.U64, ctx.U64)};
    ctx.Decorate(push_block, spv::Decoration::Block);
    ctx.MemberDecorate(push_block, 0, spv::Decoration::Offset, 0U);
    ctx.MemberDecorate(push_block, 1, spv::Decoration::Offset, 8U);
    ctx.rescaling_push_constants = AddVariable(ctx, spv::StorageClass::PushConstant, push_block);
    ctx.interfaces.push_back(ctx.rescaling_push_constants);

    ctx.mesh_info.payload_words = 2;
    ctx.mesh_info.max_vertices = 3;
    ctx.mesh_info.max_primitives = 1;
    ctx.mesh_info.topology = 4;
    for (const IR::Attribute attribute : {IR::Attribute::PositionX, IR::Attribute::PositionY,
                                          IR::Attribute::PositionZ, IR::Attribute::PositionW}) {
        ctx.mesh_info.vertex_lines.push_back(static_cast<u32>(attribute));
    }
    ctx.mesh_threads = 1;
    ctx.mesh_fallback_payload_member_index = 0;
    ctx.mesh_fallback_records_member_index = 1;

    if (ctx.stage == Stage::Task || ctx.stage == Stage::Mesh) {
        ctx.workgroup_id = AddInput(ctx, ctx.U32[3], spv::BuiltIn::WorkgroupId);
        ctx.local_invocation_id = AddInput(ctx, ctx.U32[3], spv::BuiltIn::LocalInvocationId);
        ctx.mesh_shared_u32 = ctx.TypePointer(spv::StorageClass::Workgroup, ctx.U32[1]);
    }
    if (ctx.stage == Stage::Task) {
        ctx.mesh_payload = AddWorkgroupArray(ctx, ctx.mesh_info.payload_words);
        ctx.mesh_payload_u32 = ctx.mesh_shared_u32;
    } else if (ctx.stage == Stage::Mesh) {
        ctx.mesh_attributes = AddWorkgroupArray(ctx, 128);
        ctx.mesh_map = AddWorkgroupArray(ctx, 16);
        ctx.mesh_primitive_count = AddWorkgroup(ctx, ctx.U32[1]);
    } else {
        ctx.vertex_index = AddInput(ctx, ctx.U32[1], spv::BuiltIn::VertexIndex);
        const Id position_type{ctx.TypeVector(ctx.F32[1], 4)};
        ctx.output_position = AddVariable(ctx, spv::StorageClass::Output, position_type);
        ctx.Decorate(ctx.output_position, spv::Decoration::BuiltIn, spv::BuiltIn::Position);
        ctx.interfaces.push_back(ctx.output_position);
    }
}

void EmitBody(EmitContext& ctx) {
    if (ctx.stage == Stage::Task) {
        TaskEpilogue(ctx);
    } else if (ctx.stage == Stage::Mesh) {
        MeshEpilogue(ctx);
    } else {
        EmitMeshFallbackVertexBody(ctx);
    }
}

u32 CountAlignedAccesses(const std::vector<u32>& words, spv::Op opcode) {
    u32 count{};
    for (size_t offset = 5; offset < words.size();) {
        const u32 word_count = words[offset] >> 16;
        const u32 instruction = words[offset] & 0xffffU;
        if (word_count == 0 || offset + word_count > words.size()) {
            return 0;
        }
        const bool load = opcode == spv::Op::OpLoad && instruction == static_cast<u32>(opcode) &&
                          word_count >= 6 && words[offset + 4] == static_cast<u32>(spv::MemoryAccessMask::Aligned) &&
                          words[offset + 5] == 4U;
        const bool store = opcode == spv::Op::OpStore && instruction == static_cast<u32>(opcode) &&
                           word_count >= 5 && words[offset + 3] == static_cast<u32>(spv::MemoryAccessMask::Aligned) &&
                           words[offset + 4] == 4U;
        count += load || store;
        offset += word_count;
    }
    return count;
}

bool EmitModule(Stage stage, const std::filesystem::path& path) {
    Profile profile;
    profile.supported_spirv = 0x00010400;
    RuntimeInfo runtime_info;
    runtime_info.mesh_fallback = stage != Stage::VertexB;
    runtime_info.mesh_fallback_task = stage == Stage::Mesh;
    runtime_info.mesh_fallback_vertex = stage == Stage::VertexB;
    IR::Program program;
    program.stage = stage;
    Bindings bindings{};
    EmitContext ctx{profile, runtime_info, program, bindings};
    ctx.mesh_fallback = runtime_info.mesh_fallback;
    ConfigureContext(ctx);

    const Id function{ctx.OpFunction(ctx.void_id, spv::FunctionControlMask::MaskNone,
                                     ctx.TypeFunction(ctx.void_id))};
    ctx.AddLabel();
    EmitBody(ctx);
    ctx.OpReturn();
    ctx.OpFunctionEnd();

    const bool compute = stage != Stage::VertexB;
    ctx.AddEntryPoint(compute ? spv::ExecutionModel::GLCompute : spv::ExecutionModel::Vertex,
                      function, "main", ctx.interfaces);
    if (compute) {
        ctx.AddExecutionMode(function, spv::ExecutionMode::LocalSize, 1U, 1U, 1U);
    }
    const std::vector<u32> words = ctx.Assemble();
    const u32 aligned_loads{CountAlignedAccesses(words, spv::Op::OpLoad)};
    const u32 aligned_stores{CountAlignedAccesses(words, spv::Op::OpStore)};
    const u32 min_loads = stage == Stage::Task ? 0U : 1U;
    const u32 min_stores = stage == Stage::VertexB ? 0U : 1U;
    if (aligned_loads < min_loads || aligned_stores < min_stores) {
        std::fprintf(stderr, "%s emitted %u aligned loads and %u aligned stores\n",
                     path.string().c_str(), aligned_loads, aligned_stores);
        return false;
    }
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(words.data()),
               static_cast<std::streamsize>(words.size() * sizeof(words[0])));
    return file.good();
}

} // namespace
} // namespace Shader::Backend::SPIRV

int main(int argc, char** argv) {
    using Shader::Backend::SPIRV::EmitModule;
    if (argc != 2) {
        return 2;
    }
    const std::filesystem::path output{argv[1]};
    std::filesystem::create_directories(output);
    const std::array<std::pair<Shader::Stage, const char*>, 3> stages{{
        {Shader::Stage::Task, "task.spv"},
        {Shader::Stage::Mesh, "mesh.spv"},
        {Shader::Stage::VertexB, "vertex.spv"},
    }};
    for (const auto& [stage, name] : stages) {
        if (!EmitModule(stage, output / name)) {
            return 1;
        }
        std::printf("emitted %s\n", name);
    }
    return 0;
}
