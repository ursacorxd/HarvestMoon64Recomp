// Prueba minima de deko3d antes de escribir un backend de plume para RT64.
// Valida: dispositivo, swapchain, clear, tres compute shaders con verificacion en CPU
// (patron simple, texturas bindless y division entera) y un draw con vertex/pixel shader,
// todos compilados HLSL -> SPIR-V -> spirv_cross_dksh -> GLSL -> DKSH.
//
// Resultado en pantalla:
//   borde azul + centro verde   -> todo correcto
//   borde azul + centro rojo    -> algun compute no escribio los valores esperados
//   todo azul                   -> el draw no produjo pixeles
//   todo magenta                -> no se pudieron cargar los .dksh
//   negro / cuelgue             -> fallo el dispositivo o el swapchain
// El detalle queda en sdmc:/deko3d_test.log. Pulsa + para salir.

#include <switch.h>
#include <deko3d.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>

namespace {

constexpr uint32_t FbWidth = 1280;
constexpr uint32_t FbHeight = 720;
constexpr uint32_t NumFbs = 2;
constexpr uint32_t NumValues = 256;
constexpr uint32_t ThreadsPerGroup = 64; // debe coincidir con numthreads de test_cs.hlsl

// bindless_cs: gTextures[8] con dos samplers, 8 hilos (2 por textura)
constexpr uint32_t NumBindlessTextures = 4;
constexpr uint32_t NumBindlessThreads = 8; // debe coincidir con numthreads de bindless_cs.hlsl
constexpr uint32_t NumSamplers = 2;        // 0: gNearest, 1: gLinear
constexpr uint32_t TexWidth = 2;

// division_cs: una entrada uint4 por hilo
constexpr uint32_t NumDivisions = 256;

// Slots de los .map que genera spirv_cross_dksh
constexpr uint32_t ColorUniformSlot = 2;  // color_ps.map: ubo 2 0 0
constexpr uint32_t BindlessInfoSlot = 1;  // bindless_cs.map: bindless_info 1

constexpr uint32_t CmdMemSize = 64 * 1024;
constexpr uint32_t CodeMemSize = 64 * 1024;

// Bloque de datos (CPU uncached: la CPU lo escribe y lee sin flush)
constexpr uint32_t StorageOffset = 0;
constexpr uint32_t StorageSize = NumValues * sizeof(uint32_t);
constexpr uint32_t UniformOffset = 0x400; // multiplo de DK_UNIFORM_BUF_ALIGNMENT
constexpr uint32_t UniformSize = DK_UNIFORM_BUF_ALIGNMENT;
constexpr uint32_t BindlessInfoOffset = 0x500;
constexpr uint32_t BindlessInfoSize = DK_UNIFORM_BUF_ALIGNMENT;
constexpr uint32_t ImageDescOffset = 0x600;
constexpr uint32_t SamplerDescOffset = 0x700;
constexpr uint32_t TexStagingOffset = 0x800;
constexpr uint32_t BindlessOutOffset = 0x900;
constexpr uint32_t BindlessOutSize = NumBindlessThreads * 4 * sizeof(float);
constexpr uint32_t DivInputsOffset = 0x1000;
constexpr uint32_t DivResultsOffset = 0x2000;
constexpr uint32_t DivBufferSize = NumDivisions * 4 * sizeof(uint32_t);
constexpr uint32_t DataMemSize = 0x3000;
static_assert(StorageOffset + StorageSize <= UniformOffset, "el storage buffer pisa al uniform buffer");
static_assert(UniformOffset + UniformSize <= BindlessInfoOffset, "el uniform buffer pisa la tabla bindless");
static_assert(BindlessInfoOffset + BindlessInfoSize <= ImageDescOffset, "la tabla bindless pisa los descriptores");
static_assert(ImageDescOffset % DK_IMAGE_DESCRIPTOR_ALIGNMENT == 0, "descriptores de imagen mal alineados");
static_assert(ImageDescOffset + NumBindlessTextures * sizeof(DkImageDescriptor) <= SamplerDescOffset, "los descriptores de imagen pisan a los de sampler");
static_assert(SamplerDescOffset % DK_SAMPLER_DESCRIPTOR_ALIGNMENT == 0, "descriptores de sampler mal alineados");
static_assert(SamplerDescOffset + NumSamplers * sizeof(DkSamplerDescriptor) <= TexStagingOffset, "los descriptores de sampler pisan el staging");
static_assert(TexStagingOffset + NumBindlessTextures * TexWidth * 4 <= BindlessOutOffset, "el staging pisa la salida bindless");
static_assert(BindlessOutOffset + BindlessOutSize <= DivInputsOffset, "la salida bindless pisa las entradas de division");
static_assert(DivInputsOffset + DivBufferSize <= DivResultsOffset, "las entradas de division pisan los resultados");
static_assert(DivResultsOffset + DivBufferSize <= DataMemSize, "los buffers no caben en el bloque de datos");
static_assert(DataMemSize % DK_MEMBLOCK_ALIGNMENT == 0, "tamano de bloque no alineado");

// Copia de DkshHeader (source/dksh.h de deko3d, no se instala con la libreria)
struct DkshHeader {
    uint32_t magic;
    uint32_t header_sz;
    uint32_t control_sz;
    uint32_t code_sz;
    uint32_t programs_off;
    uint32_t num_programs;
};
constexpr uint32_t DkshMagic = 0x48534B44; // "DKSH"

FILE* g_log = nullptr;

void logMsg(const char* fmt, ...) {
    va_list va;
    va_start(va, fmt);
    vfprintf(g_log != nullptr ? g_log : stderr, fmt, va);
    va_end(va);
    if (g_log != nullptr) {
        fflush(g_log);
    }
}

void debugCallback(void*, const char* context, DkResult result, const char* message) {
    logMsg("deko3d [%s] resultado=%d: %s\n", context, (int)result, message != nullptr ? message : "");
}

uint32_t alignUp(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

// Carga el .dksh completo (control + codigo) en la memoria de codigo; deko3d lee
// el control desde ahi cuando DkShaderMaker::control es NULL.
bool loadShader(DkShader* shader, const char* path, DkMemBlock codeMem, uint32_t* codeOffset) {
    FILE* f = fopen(path, "rb");
    if (f == nullptr) {
        logMsg("No se pudo abrir %s\n", path);
        return false;
    }

    DkshHeader hdr;
    if (fread(&hdr, sizeof(hdr), 1, f) != 1 || hdr.magic != DkshMagic) {
        logMsg("%s no es un DKSH valido\n", path);
        fclose(f);
        return false;
    }

    uint32_t fileSize = hdr.control_sz + hdr.code_sz;
    uint32_t usable = dkMemBlockGetSize(codeMem) - DK_SHADER_CODE_UNUSABLE_SIZE;
    if (*codeOffset + fileSize > usable) {
        logMsg("%s no cabe en la memoria de codigo (%u bytes)\n", path, fileSize);
        fclose(f);
        return false;
    }

    uint8_t* dst = (uint8_t*)dkMemBlockGetCpuAddr(codeMem) + *codeOffset;
    rewind(f);
    bool ok = fread(dst, 1, fileSize, f) == fileSize;
    fclose(f);
    if (!ok) {
        logMsg("Lectura incompleta de %s\n", path);
        return false;
    }

    DkShaderMaker maker;
    dkShaderMakerDefaults(&maker, codeMem, *codeOffset);
    dkShaderInitialize(shader, &maker);
    logMsg("Shader %s cargado (control=%u codigo=%u offset=0x%x)\n", path, hdr.control_sz, hdr.code_sz, *codeOffset);

    *codeOffset = alignUp(*codeOffset + fileSize, DK_SHADER_CODE_ALIGNMENT);
    return true;
}

// Ejecuta test_cs, espera a la GPU y comprueba los valores en la CPU
bool runComputeTest(DkQueue queue, DkCmdBuf cmdbuf, const DkShader* computeShader, DkMemBlock dataMem) {
    uint32_t* values = (uint32_t*)((uint8_t*)dkMemBlockGetCpuAddr(dataMem) + StorageOffset);
    for (uint32_t i = 0; i < NumValues; i++) {
        values[i] = 0xDEADBEEF;
    }

    DkShader const* shaders[] = { computeShader };
    dkCmdBufBindShaders(cmdbuf, DkStageFlag_Compute, shaders, 1);
    dkCmdBufBindStorageBuffer(cmdbuf, DkStage_Compute, 0, dkMemBlockGetGpuAddr(dataMem) + StorageOffset, StorageSize);
    dkCmdBufDispatchCompute(cmdbuf, NumValues / ThreadsPerGroup, 1, 1);
    dkQueueSubmitCommands(queue, dkCmdBufFinishList(cmdbuf));
    // waitIdle senaliza un fence con flush, asi que la L2 de la GPU llega a memoria
    dkQueueWaitIdle(queue);

    uint32_t errors = 0;
    for (uint32_t i = 0; i < NumValues; i++) {
        uint32_t expected = i * i + 7;
        if (values[i] != expected) {
            if (errors < 8) {
                logMsg("Compute: valor[%u] = 0x%08x, esperado 0x%08x\n", i, values[i], expected);
            }
            errors++;
        }
    }
    logMsg("Compute: %u/%u valores correctos\n", NumValues - errors, NumValues);
    return errors == 0;
}

uint8_t* dataPtr(DkMemBlock dataMem, uint32_t offset) {
    return (uint8_t*)dkMemBlockGetCpuAddr(dataMem) + offset;
}

// Texel t (0 o 1) de la textura i, en RGBA8. Los promedios t0/t1 son exactos en 8 bits.
void bindlessTexel(uint32_t i, uint32_t t, uint8_t out[4]) {
    if (t == 0) {
        out[0] = (uint8_t)(0x10 * i); out[1] = 0x40; out[2] = 0x80; out[3] = 0xFF;
    }
    else {
        out[0] = (uint8_t)(0x10 * i + 0x20); out[1] = 0xC0; out[2] = 0x00; out[3] = 0xFF;
    }
}

// bindless_cs: sube NumBindlessTextures texturas de 2x1, crea los descriptores de imagen y
// sampler y rellena la tabla bindless igual que lo haria el backend de plume:
//   dkBindless[k] = (indice de la primera imagen del array, indice del sampler << 20)
bool runBindlessTest(DkDevice device, DkQueue queue, DkCmdBuf cmdbuf, const DkShader* shader, DkMemBlock dataMem) {
    DkImageLayoutMaker layoutMaker;
    dkImageLayoutMakerDefaults(&layoutMaker, device);
    layoutMaker.format = DkImageFormat_RGBA8_Unorm;
    layoutMaker.dimensions[0] = TexWidth;
    layoutMaker.dimensions[1] = 1;
    DkImageLayout texLayout;
    dkImageLayoutInitialize(&texLayout, &layoutMaker);

    uint32_t texSize = alignUp((uint32_t)dkImageLayoutGetSize(&texLayout), dkImageLayoutGetAlignment(&texLayout));
    DkMemBlockMaker memMaker;
    dkMemBlockMakerDefaults(&memMaker, device, alignUp(NumBindlessTextures * texSize, DK_MEMBLOCK_ALIGNMENT));
    memMaker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    DkMemBlock texMem = dkMemBlockCreate(&memMaker);

    DkImage textures[NumBindlessTextures];
    DkImageDescriptor* imageDescs = (DkImageDescriptor*)dataPtr(dataMem, ImageDescOffset);
    uint8_t* staging = dataPtr(dataMem, TexStagingOffset);
    for (uint32_t i = 0; i < NumBindlessTextures; i++) {
        dkImageInitialize(&textures[i], &texLayout, texMem, i * texSize);
        for (uint32_t t = 0; t < TexWidth; t++) {
            bindlessTexel(i, t, staging + (i * TexWidth + t) * 4);
        }

        DkImageView view;
        dkImageViewDefaults(&view, &textures[i]);
        DkCopyBuf src = { dkMemBlockGetGpuAddr(dataMem) + TexStagingOffset + i * TexWidth * 4, 0, 0 };
        DkImageRect rect = { 0, 0, 0, TexWidth, 1, 1 };
        dkCmdBufCopyBufferToImage(cmdbuf, &src, &view, &rect, 0);
        dkImageDescriptorInitialize(&imageDescs[i], &view, false, false);
    }

    DkSamplerDescriptor* samplerDescs = (DkSamplerDescriptor*)dataPtr(dataMem, SamplerDescOffset);
    for (uint32_t s = 0; s < NumSamplers; s++) {
        DkSampler sampler;
        dkSamplerDefaults(&sampler);
        DkFilter filter = s == 0 ? DkFilter_Nearest : DkFilter_Linear;
        sampler.minFilter = filter;
        sampler.magFilter = filter;
        sampler.mipFilter = DkMipFilter_None;
        sampler.wrapMode[0] = sampler.wrapMode[1] = sampler.wrapMode[2] = DkWrapMode_ClampToEdge;
        dkSamplerDescriptorInitialize(&samplerDescs[s], &sampler);
    }

    // bindless_cs.map: bindless 0 -> gTextures + gNearest, bindless 1 -> gTextures + gLinear
    uint32_t* info = (uint32_t*)dataPtr(dataMem, BindlessInfoOffset);
    for (uint32_t k = 0; k < NumSamplers; k++) {
        info[k * 4 + 0] = 0;       // gTextures empieza en la imagen 0 del descriptor set
        info[k * 4 + 1] = k << 20; // mismo formato que dkMakeTextureHandle
        info[k * 4 + 2] = 0;
        info[k * 4 + 3] = 0;
    }

    float* out = (float*)dataPtr(dataMem, BindlessOutOffset);
    for (uint32_t i = 0; i < NumBindlessThreads * 4; i++) {
        out[i] = -1.0f;
    }

    // La copia tiene que terminar antes de muestrear, y los descriptores los escribio la CPU
    dkCmdBufBarrier(cmdbuf, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
    dkCmdBufBindImageDescriptorSet(cmdbuf, dkMemBlockGetGpuAddr(dataMem) + ImageDescOffset, NumBindlessTextures);
    dkCmdBufBindSamplerDescriptorSet(cmdbuf, dkMemBlockGetGpuAddr(dataMem) + SamplerDescOffset, NumSamplers);

    DkShader const* shaders[] = { shader };
    dkCmdBufBindShaders(cmdbuf, DkStageFlag_Compute, shaders, 1);
    dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Compute, BindlessInfoSlot, dkMemBlockGetGpuAddr(dataMem) + BindlessInfoOffset, BindlessInfoSize);
    dkCmdBufBindStorageBuffer(cmdbuf, DkStage_Compute, 0, dkMemBlockGetGpuAddr(dataMem) + BindlessOutOffset, BindlessOutSize);
    dkCmdBufDispatchCompute(cmdbuf, 1, 1, 1);
    dkQueueSubmitCommands(queue, dkCmdBufFinishList(cmdbuf));
    dkQueueWaitIdle(queue);

    // El filtrado lineal de la GPU tiene precision limitada: se tolera algo mas de 1/255
    const float tolerance = 1.5f / 255.0f;
    uint32_t errors = 0;
    for (uint32_t id = 0; id < NumBindlessThreads; id++) {
        uint32_t i = id >> 1;
        uint8_t t0[4], t1[4];
        bindlessTexel(i, 0, t0);
        bindlessTexel(i, 1, t1);
        bool linear = (id & 1) != 0;
        bool ok = true;
        float expected[4];
        for (uint32_t c = 0; c < 4; c++) {
            expected[c] = linear ? (t0[c] + t1[c]) / (2.0f * 255.0f) : t1[c] / 255.0f;
            float diff = out[id * 4 + c] - expected[c];
            if (diff > tolerance || diff < -tolerance) {
                ok = false;
            }
        }
        if (!ok) {
            logMsg("Bindless: hilo %u (textura %u, %s) = (%.4f %.4f %.4f %.4f), esperado (%.4f %.4f %.4f %.4f)\n",
                id, i, linear ? "linear" : "nearest",
                out[id * 4 + 0], out[id * 4 + 1], out[id * 4 + 2], out[id * 4 + 3],
                expected[0], expected[1], expected[2], expected[3]);
            errors++;
        }
    }
    logMsg("Bindless: %u/%u hilos correctos\n", NumBindlessThreads - errors, NumBindlessThreads);

    dkMemBlockDestroy(texMem);
    return errors == 0;
}

// division_cs: casos limite (precision de 2^24, signos, valores maximos) y pseudoaleatorios.
// Se evitan b == 0 e INT_MIN / -1, que no estan definidos.
bool runDivisionTest(DkQueue queue, DkCmdBuf cmdbuf, const DkShader* shader, DkMemBlock dataMem) {
    static const uint32_t uintCases[][2] = {
        { 0xFFFFFFFFu, 1u }, { 0xFFFFFFFFu, 0xFFFFFFFFu }, { 0xFFFFFFFEu, 0xFFFFFFFFu }, { 0x80000000u, 3u },
        { 16777217u, 1u }, { 16777217u, 3u }, { 0xFFFFFFFFu, 3u }, { 0xFFFFFFFFu, 0x10000u },
        { 100u, 7u }, { 0u, 5u }, { 7u, 100u }, { 0x7FFFFFFFu, 0x7FFFFFFEu },
    };
    static const int32_t intCases[][2] = {
        { -7, 2 }, { 7, -2 }, { -7, -2 }, { 0x7FFFFFFF, -1 },
        { (int32_t)0x80000000, 1 }, { (int32_t)0x80000001, 7 }, { -16777217, 3 }, { 0, -5 },
        { 16777217, -1 }, { -100, 7 }, { 0x7FFFFFFF, 0x7FFFFFFF }, { (int32_t)0x80000000, 0x7FFFFFFF },
    };
    constexpr uint32_t NumCases = sizeof(uintCases) / sizeof(uintCases[0]);
    static_assert(NumCases == sizeof(intCases) / sizeof(intCases[0]), "mismo numero de casos uint e int");

    uint32_t* inputs = (uint32_t*)dataPtr(dataMem, DivInputsOffset);
    uint32_t* results = (uint32_t*)dataPtr(dataMem, DivResultsOffset);
    uint32_t seed = 0x12345678u;
    auto next = [&seed]() {
        seed = seed * 1664525u + 1013904223u;
        return seed;
    };
    for (uint32_t i = 0; i < NumDivisions; i++) {
        uint32_t a, b;
        int32_t ia, ib;
        if (i < NumCases) {
            a = uintCases[i][0];
            b = uintCases[i][1];
            ia = intCases[i][0];
            ib = intCases[i][1];
        }
        else {
            // Divisores de distintos tamanos: los pequenos son los que mas sufren con la emulacion
            a = next();
            b = next() >> (next() % 32);
            ia = (int32_t)next();
            ib = (int32_t)(next() >> (next() % 32 + 1)) * ((next() & 1) ? 1 : -1);
            if (b == 0) {
                b = 1;
            }
            if (ib == 0 || (ia == (int32_t)0x80000000 && ib == -1)) {
                ib = 3;
            }
        }
        inputs[i * 4 + 0] = a;
        inputs[i * 4 + 1] = b;
        inputs[i * 4 + 2] = (uint32_t)ia;
        inputs[i * 4 + 3] = (uint32_t)ib;
        results[i * 4 + 0] = results[i * 4 + 1] = results[i * 4 + 2] = results[i * 4 + 3] = 0xDEADBEEF;
    }

    DkShader const* shaders[] = { shader };
    dkCmdBufBindShaders(cmdbuf, DkStageFlag_Compute, shaders, 1);
    // division_cs.map: ssbo 0 = Inputs, ssbo 1 = Results
    dkCmdBufBindStorageBuffer(cmdbuf, DkStage_Compute, 0, dkMemBlockGetGpuAddr(dataMem) + DivInputsOffset, DivBufferSize);
    dkCmdBufBindStorageBuffer(cmdbuf, DkStage_Compute, 1, dkMemBlockGetGpuAddr(dataMem) + DivResultsOffset, DivBufferSize);
    dkCmdBufDispatchCompute(cmdbuf, NumDivisions / ThreadsPerGroup, 1, 1);
    dkQueueSubmitCommands(queue, dkCmdBufFinishList(cmdbuf));
    dkQueueWaitIdle(queue);

    uint32_t uintErrors = 0, intErrors = 0;
    for (uint32_t i = 0; i < NumDivisions; i++) {
        uint32_t a = inputs[i * 4 + 0], b = inputs[i * 4 + 1];
        int32_t ia = (int32_t)inputs[i * 4 + 2], ib = (int32_t)inputs[i * 4 + 3];
        const uint32_t* r = &results[i * 4];
        if (r[0] != a / b || r[1] != a % b) {
            if (uintErrors < 8) {
                logMsg("Division uint[%u]: %u / %u = %u r %u, esperado %u r %u\n", i, a, b, r[0], r[1], a / b, a % b);
            }
            uintErrors++;
        }
        if ((int32_t)r[2] != ia / ib || (int32_t)r[3] != ia % ib) {
            if (intErrors < 8) {
                logMsg("Division int[%u]: %d / %d = %d r %d, esperado %d r %d\n", i, ia, ib, (int32_t)r[2], (int32_t)r[3], ia / ib, ia % ib);
            }
            intErrors++;
        }
    }
    logMsg("Division: uint %u/%u correctas, int %u/%u correctas\n", NumDivisions - uintErrors, NumDivisions, NumDivisions - intErrors, NumDivisions);
    return uintErrors == 0 && intErrors == 0;
}

} // namespace

int main(int, char**) {
    g_log = fopen("sdmc:/deko3d_test.log", "w");
    logMsg("deko3d test iniciado\n");

    Result rc = romfsInit();
    if (R_FAILED(rc)) {
        logMsg("romfsInit fallo: 0x%x\n", rc);
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    DkDeviceMaker deviceMaker;
    dkDeviceMakerDefaults(&deviceMaker);
    deviceMaker.cbDebug = debugCallback;
    DkDevice device = dkDeviceCreate(&deviceMaker);
    logMsg("Dispositivo creado\n");

    // Framebuffers y swapchain
    DkImageLayoutMaker layoutMaker;
    dkImageLayoutMakerDefaults(&layoutMaker, device);
    layoutMaker.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
    layoutMaker.format = DkImageFormat_RGBA8_Unorm;
    layoutMaker.dimensions[0] = FbWidth;
    layoutMaker.dimensions[1] = FbHeight;
    DkImageLayout fbLayout;
    dkImageLayoutInitialize(&fbLayout, &layoutMaker);

    uint32_t fbSize = alignUp((uint32_t)dkImageLayoutGetSize(&fbLayout), dkImageLayoutGetAlignment(&fbLayout));
    DkMemBlockMaker memMaker;
    dkMemBlockMakerDefaults(&memMaker, device, alignUp(NumFbs * fbSize, DK_MEMBLOCK_ALIGNMENT));
    memMaker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    DkMemBlock fbMem = dkMemBlockCreate(&memMaker);

    DkImage framebuffers[NumFbs];
    DkImage const* fbPtrs[NumFbs];
    for (uint32_t i = 0; i < NumFbs; i++) {
        dkImageInitialize(&framebuffers[i], &fbLayout, fbMem, i * fbSize);
        fbPtrs[i] = &framebuffers[i];
    }

    DkSwapchainMaker swapchainMaker;
    dkSwapchainMakerDefaults(&swapchainMaker, device, nwindowGetDefault(), fbPtrs, NumFbs);
    DkSwapchain swapchain = dkSwapchainCreate(&swapchainMaker);
    logMsg("Swapchain creado (%ux%u, %u bytes por imagen)\n", FbWidth, FbHeight, fbSize);

    // Memoria de comandos, codigo y datos
    dkMemBlockMakerDefaults(&memMaker, device, CmdMemSize);
    DkMemBlock cmdMem = dkMemBlockCreate(&memMaker);

    dkMemBlockMakerDefaults(&memMaker, device, CodeMemSize);
    memMaker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    DkMemBlock codeMem = dkMemBlockCreate(&memMaker);

    dkMemBlockMakerDefaults(&memMaker, device, DataMemSize);
    DkMemBlock dataMem = dkMemBlockCreate(&memMaker);

    DkCmdBufMaker cmdbufMaker;
    dkCmdBufMakerDefaults(&cmdbufMaker, device);
    DkCmdBuf cmdbuf = dkCmdBufCreate(&cmdbufMaker);
    dkCmdBufAddMemory(cmdbuf, cmdMem, 0, CmdMemSize);

    DkQueueMaker queueMaker;
    dkQueueMakerDefaults(&queueMaker, device);
    queueMaker.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute;
    DkQueue queue = dkQueueCreate(&queueMaker);

    DkShader computeShader, bindlessShader, divisionShader, vertexShader, pixelShader;
    uint32_t codeOffset = 0;
    bool shadersLoaded =
        loadShader(&computeShader, "romfs:/shaders/test_cs.dksh", codeMem, &codeOffset) &&
        loadShader(&bindlessShader, "romfs:/shaders/bindless_cs.dksh", codeMem, &codeOffset) &&
        loadShader(&divisionShader, "romfs:/shaders/division_cs.dksh", codeMem, &codeOffset) &&
        loadShader(&vertexShader, "romfs:/shaders/fullscreen_vs.dksh", codeMem, &codeOffset) &&
        loadShader(&pixelShader, "romfs:/shaders/color_ps.dksh", codeMem, &codeOffset);

    // Se ejecutan todos aunque falle uno, para que el log tenga el resultado de cada prueba
    bool basicOk = shadersLoaded && runComputeTest(queue, cmdbuf, &computeShader, dataMem);
    bool bindlessOk = shadersLoaded && runBindlessTest(device, queue, cmdbuf, &bindlessShader, dataMem);
    bool divisionOk = shadersLoaded && runDivisionTest(queue, cmdbuf, &divisionShader, dataMem);
    bool computeOk = basicOk && bindlessOk && divisionOk;
    if (dkQueueIsInErrorState(queue)) {
        logMsg("La cola quedo en estado de error tras los compute\n");
    }

    float* color = (float*)((uint8_t*)dkMemBlockGetCpuAddr(dataMem) + UniformOffset);
    color[0] = computeOk ? 0.0f : 1.0f;
    color[1] = computeOk ? 1.0f : 0.0f;
    color[2] = 0.0f;
    color[3] = 1.0f;

    // Una lista por framebuffer para enlazarlo como render target
    DkCmdList bindFbCmds[NumFbs];
    for (uint32_t i = 0; i < NumFbs; i++) {
        DkImageView colorTarget;
        dkImageViewDefaults(&colorTarget, &framebuffers[i]);
        dkCmdBufBindRenderTarget(cmdbuf, &colorTarget, nullptr);
        bindFbCmds[i] = dkCmdBufFinishList(cmdbuf);
    }

    // Lista de render: clear a pantalla completa y triangulo en el centro
    DkViewport fullViewport = { 0.0f, 0.0f, (float)FbWidth, (float)FbHeight, 0.0f, 1.0f };
    DkViewport centerViewport = { FbWidth / 4.0f, FbHeight / 4.0f, FbWidth / 2.0f, FbHeight / 2.0f, 0.0f, 1.0f };
    DkScissor fullScissor = { 0, 0, FbWidth, FbHeight };
    dkCmdBufSetViewports(cmdbuf, 0, &fullViewport, 1);
    dkCmdBufSetScissors(cmdbuf, 0, &fullScissor, 1);
    if (shadersLoaded) {
        dkCmdBufClearColorFloat(cmdbuf, 0, DkColorMask_RGBA, 0.0f, 0.0f, 1.0f, 1.0f);

        DkRasterizerState rasterizerState;
        dkRasterizerStateDefaults(&rasterizerState);
        rasterizerState.cullMode = DkFace_None;
        DkColorState colorState;
        dkColorStateDefaults(&colorState);
        DkColorWriteState colorWriteState;
        dkColorWriteStateDefaults(&colorWriteState);

        DkShader const* graphicsShaders[] = { &vertexShader, &pixelShader };
        dkCmdBufBindShaders(cmdbuf, DkStageFlag_GraphicsMask, graphicsShaders, 2);
        dkCmdBufBindUniformBuffer(cmdbuf, DkStage_Fragment, ColorUniformSlot, dkMemBlockGetGpuAddr(dataMem) + UniformOffset, UniformSize);
        dkCmdBufBindRasterizerState(cmdbuf, &rasterizerState);
        dkCmdBufBindColorState(cmdbuf, &colorState);
        dkCmdBufBindColorWriteState(cmdbuf, &colorWriteState);
        dkCmdBufBindVtxAttribState(cmdbuf, nullptr, 0);
        dkCmdBufBindVtxBufferState(cmdbuf, nullptr, 0);
        dkCmdBufSetViewports(cmdbuf, 0, &centerViewport, 1);
        dkCmdBufDraw(cmdbuf, DkPrimitive_Triangles, 3, 1, 0, 0);
    }
    else {
        dkCmdBufClearColorFloat(cmdbuf, 0, DkColorMask_RGBA, 1.0f, 0.0f, 1.0f, 1.0f);
    }
    DkCmdList renderCmds = dkCmdBufFinishList(cmdbuf);

    logMsg("Resultado: shaders=%s compute=%s bindless=%s division=%s. Pulsa + para salir\n", shadersLoaded ? "ok" : "fallo",
        basicOk ? "ok" : "fallo", bindlessOk ? "ok" : "fallo", divisionOk ? "ok" : "fallo");

    bool loggedFirstFrame = false;
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) {
            break;
        }

        int slot = dkQueueAcquireImage(queue, swapchain);
        dkQueueSubmitCommands(queue, bindFbCmds[slot]);
        dkQueueSubmitCommands(queue, renderCmds);
        dkQueuePresentImage(queue, swapchain, slot);

        if (!loggedFirstFrame) {
            dkQueueWaitIdle(queue);
            logMsg("Primer frame presentado%s\n", dkQueueIsInErrorState(queue) ? " (cola en estado de error)" : "");
            loggedFirstFrame = true;
        }
    }

    dkQueueWaitIdle(queue);
    dkQueueDestroy(queue);
    dkCmdBufDestroy(cmdbuf);
    dkSwapchainDestroy(swapchain);
    dkMemBlockDestroy(dataMem);
    dkMemBlockDestroy(codeMem);
    dkMemBlockDestroy(cmdMem);
    dkMemBlockDestroy(fbMem);
    dkDeviceDestroy(device);

    logMsg("Fin\n");
    romfsExit();
    if (g_log != nullptr) {
        fclose(g_log);
    }
    return 0;
}
