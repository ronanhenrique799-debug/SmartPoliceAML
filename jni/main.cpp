#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <cmath>
#include <cstdint>
#include <vector>
#include <algorithm>

MYMODCFG(net.rnz.smartpolice, Smart Police AI, 1.0, RNZ)

// ==========================================================
// ESTRUTURAS BASICAS DA ENGINE (RENDERWARE / GTA SA)
// ==========================================================
struct CVector
{
    float x, y, z;
};

struct RwMatrix
{
    CVector right;
    uint32_t flags;
    CVector up;
    uint32_t pad1;
    CVector at;
    uint32_t pad2;
    CVector pos;
    uint32_t pad3;
};

// Ponteiros para funcoes nativas da libGTASA.so
static uintptr_t pGTASA = 0;
static void* hGTASA = nullptr;

using fnFindPlayerPed = void* (*)(int playerIndex);
using fnFindPlayerVehicle = void* (*)(int playerIndex, bool bIncludeRemote);
using fnSetAcquaintance = void (*)(int acquaintanceType, int pedType, int targetPedType);
using fnGiveWeapon = void (*)(void* ped, int weaponType, unsigned int ammo, bool likeUnused);
using fnSetCurrentWeapon = void (*)(void* ped, int weaponType);
using fnGetWeaponInfo = void* (*)(int weaponType, signed char skill);

static fnFindPlayerPed FindPlayerPed = nullptr;
static fnFindPlayerVehicle FindPlayerVehicle = nullptr;
static fnSetAcquaintance CPedType_SetAcquaintance = nullptr;
static fnGiveWeapon CPed_GiveWeapon = nullptr;
static fnSetCurrentWeapon CPed_SetCurrentWeapon = nullptr;
static fnGetWeaponInfo CWeaponInfo_GetWeaponInfo = nullptr;

// ==========================================================
// CONFIGURACOES (SmartPolice.ini)
// ==========================================================
static bool g_AttackGroveAllies = true;
static bool g_SquadFormations = true;
static bool g_AmbushLogic = true;
static bool g_SmartLoadout = true;
static float g_AmbushLookahead = 32.0f;
static float g_SquadRadius = 45.0f;

// Controle de estado e lista de policiais ativos no quadro
static uint32_t g_TickCounter = 0;
static std::vector<void*> g_ActiveCops;
static CVector g_LastPlayerPos = {0.0f, 0.0f, 0.0f};
static CVector g_PlayerVelocity = {0.0f, 0.0f, 0.0f};
static bool g_HasLastPos = false;

// ==========================================================
// FUNCOES AUXILIARES DE POSICAO E VETOR
// ==========================================================
static CVector GetEntityPosition(void* entity)
{
    CVector out = {0.0f, 0.0f, 0.0f};
    if (!entity) return out;

#ifdef __aarch64__
    RwMatrix* mat = *reinterpret_cast<RwMatrix**>(reinterpret_cast<uintptr_t>(entity) + 0x20);
    if (mat) return mat->pos;
    return *reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(entity) + 0x08);
#else
    RwMatrix* mat = *reinterpret_cast<RwMatrix**>(reinterpret_cast<uintptr_t>(entity) + 0x14);
    if (mat) return mat->pos;
    return *reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(entity) + 0x04);
#endif
}

static void SetEntityPosition(void* entity, const CVector& pos)
{
    if (!entity) return;

#ifdef __aarch64__
    RwMatrix* mat = *reinterpret_cast<RwMatrix**>(reinterpret_cast<uintptr_t>(entity) + 0x20);
    if (mat)
    {
        mat->pos = pos;
        return;
    }
    *reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(entity) + 0x08) = pos;
#else
    RwMatrix* mat = *reinterpret_cast<RwMatrix**>(reinterpret_cast<uintptr_t>(entity) + 0x14);
    if (mat)
    {
        mat->pos = pos;
        return;
    }
    *reinterpret_cast<CVector*>(reinterpret_cast<uintptr_t>(entity) + 0x04) = pos;
#endif
}

static float Distance2D(const CVector& a, const CVector& b)
{
    float dx = a.x - b.x;
    float dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

// ==========================================================
// RELACOES DE GANGUE: POLICIA ATIRA NOS ALIADOS DA GROVE
// ==========================================================
static void ApplyPoliceAlliesHostility()
{
    if (!g_AttackGroveAllies || !CPedType_SetAcquaintance) return;

    // PedType 6 = COP | PedType 8 = GROVE (GANG2) | PedType 15 = MISSION1 (aliados de scripts)
    // Acquaintance 4 = HATE (odeia / ataca automaticamente)
    CPedType_SetAcquaintance(4, 6, 8);
    CPedType_SetAcquaintance(4, 6, 15);
}

// ==========================================================
// MELHORIA TATICA NAS ARMAS POLICIAIS (CWeaponInfo)
// ==========================================================
static void UpgradePoliceWeapons()
{
    if (!CWeaponInfo_GetWeaponInfo) return;

    // Armas usadas pela policia: 22 (Colt45), 25 (Shotgun), 29 (MP5), 31 (M4)
    const int copWeapons[] = {22, 25, 29, 31};
    for (int wep : copWeapons)
    {
        void* info = CWeaponInfo_GetWeaponInfo(wep, 1);
        if (!info) continue;

        // Aumenta alcance de trava/tiro e precisao mantendo estabilidade
        float* targetRange = reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(info) + 0x08);
        float* weaponRange = reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(info) + 0x0C);
        if (*targetRange > 5.0f && *targetRange < 85.0f) *targetRange += 15.0f;
        if (*weaponRange > 5.0f && *weaponRange < 95.0f) *weaponRange += 15.0f;
    }
}

// ==========================================================
// LOGICA TATICA DE ESQUADRAO, EMBOSCADA E ARMAMENTO DINAMICO
// ==========================================================
static void ProcessTacticalSquads(void* playerPed, int wantedLevel)
{
    if (!playerPed || g_ActiveCops.empty()) return;

    CVector playerPos = GetEntityPosition(playerPed);

    // Calcula velocidade/direcao aproximada do jogador para prever emboscadas
    if (g_HasLastPos)
    {
        g_PlayerVelocity.x = playerPos.x - g_LastPlayerPos.x;
        g_PlayerVelocity.y = playerPos.y - g_LastPlayerPos.y;
        g_PlayerVelocity.z = 0.0f;
    }
    g_LastPlayerPos = playerPos;
    g_HasLastPos = true;

    float speed = std::sqrt(g_PlayerVelocity.x * g_PlayerVelocity.x + g_PlayerVelocity.y * g_PlayerVelocity.y);
    CVector dir = {0.0f, 1.0f, 0.0f};
    if (speed > 0.15f)
    {
        dir.x = g_PlayerVelocity.x / speed;
        dir.y = g_PlayerVelocity.y / speed;
    }

    // Vetor perpendicular (esquerda/direita) para flanqueamento em grupo
    CVector side = {-dir.y, dir.x, 0.0f};

    // Ponto previsto de emboscada adiante da rota do jogador
    CVector ambushPoint = {
        playerPos.x + dir.x * g_AmbushLookahead,
        playerPos.y + dir.y * g_AmbushLookahead,
        playerPos.z
    };

    int squadIndex = 0;
    for (void* cop : g_ActiveCops)
    {
        if (!cop || cop == playerPed) continue;

        CVector copPos = GetEntityPosition(cop);
        float distToPlayer = Distance2D(copPos, playerPos);

        // Ignora policiais muito longe para nao bugar streaming
        if (distToPlayer > 140.0f || distToPlayer < 1.5f) continue;

        // 1. Arsenal inteligente conforme estrelas de procurado
        if (g_SmartLoadout && CPed_GiveWeapon && CPed_SetCurrentWeapon && wantedLevel >= 2)
        {
            if (wantedLevel >= 3)
            {
                int heavyWep = (squadIndex % 2 == 0) ? 31 : 29; // M4 e MP5
                CPed_GiveWeapon(cop, heavyWep, 999, false);
                CPed_SetCurrentWeapon(cop, heavyWep);
            }
            else if (distToPlayer < 22.0f)
            {
                CPed_GiveWeapon(cop, 25, 120, false); // Shotgun em curta distancia
                CPed_SetCurrentWeapon(cop, 25);
            }
            else
            {
                CPed_GiveWeapon(cop, 29, 300, false); // MP5 em media distancia
                CPed_SetCurrentWeapon(cop, 29);
            }
        }

        // 2. Emboscada e agrupamento tatico (flanqueamento em esquadrao)
        int role = squadIndex % 3; // 0 = frente/emboscada, 1 = flanco esquerdo, 2 = flanco direito

        if (g_AmbushLogic && wantedLevel >= 2 && speed > 0.35f && role == 0 && distToPlayer > 48.0f && distToPlayer < 115.0f)
        {
            // Reposiciona levemente o batedor para interceptar adiante da rota fora do corpo a corpo
            CVector interceptPos = {
                ambushPoint.x + side.x * 6.0f,
                ambushPoint.y + side.y * 6.0f,
                copPos.z
            };
            SetEntityPosition(cop, interceptPos);
        }
        else if (g_SquadFormations && distToPlayer > 12.0f && distToPlayer < g_SquadRadius)
        {
            // Evita que todos corram empilhados na mesma linha (abre formacao lateral)
            float lateralShift = (role == 1) ? -0.45f : ((role == 2) ? 0.45f : 0.0f);
            if (lateralShift != 0.0f)
            {
                CVector flankStep = {
                    copPos.x + side.x * lateralShift,
                    copPos.y + side.y * lateralShift,
                    copPos.z
                };
                SetEntityPosition(cop, flankStep);
            }
        }

        squadIndex++;
    }
}

// ==========================================================
// HOOKS NA libGTASA.so
// ==========================================================
DECL_HOOKv(CCopPed_ProcessControl, void* self)
{
    CCopPed_ProcessControl(self);

    if (self && std::find(g_ActiveCops.begin(), g_ActiveCops.end(), self) == g_ActiveCops.end())
    {
        if (g_ActiveCops.size() < 24)
        {
            g_ActiveCops.push_back(self);
        }
    }
}

DECL_HOOKv(CGame_Process)
{
    CGame_Process();

    g_TickCounter++;

    // Executa a cada 30 frames (~0.5s) para manter FPS alto e zero travamento
    if ((g_TickCounter % 30) == 0)
    {
        ApplyPoliceAlliesHostility();

        void* playerPed = FindPlayerPed ? FindPlayerPed(0) : nullptr;
        if (playerPed)
        {
            // Estima nivel de procurado ativo pela presenca de policiais em combate
            int estimatedWanted = (g_ActiveCops.size() >= 6) ? 3 : ((g_ActiveCops.size() >= 2) ? 2 : 1);
            ProcessTacticalSquads(playerPed, estimatedWanted);
        }

        // Limpa lista de policiais para coletar apenas os ativos no proximo ciclo
        g_ActiveCops.clear();
    }
}

// ==========================================================
// INICIALIZACAO DO MOD NO AML 2.0
// ==========================================================
extern "C" void OnModLoad()
{
    logger->SetTag("SmartPoliceAML");

    // Carrega/cria configuracoes em /Android/data/com.rockstargames.gtasa/configs/SmartPolice.ini
    g_AttackGroveAllies = cfg->GetBool("Tactics", "AttackGroveAllies", true);
    g_SquadFormations   = cfg->GetBool("Tactics", "SquadFormations", true);
    g_AmbushLogic       = cfg->GetBool("Tactics", "AmbushLogic", true);
    g_SmartLoadout      = cfg->GetBool("Tactics", "SmartLoadout", true);
    g_AmbushLookahead   = cfg->GetFloat("Tactics", "AmbushLookahead", 32.0f);
    g_SquadRadius       = cfg->GetFloat("Tactics", "SquadRadius", 45.0f);
    cfg->Save();

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");

    if (!pGTASA || !hGTASA)
    {
        logger->Error("Nao foi possivel localizar libGTASA.so!");
        return;
    }

    FindPlayerPed             = reinterpret_cast<fnFindPlayerPed>(aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    FindPlayerVehicle         = reinterpret_cast<fnFindPlayerVehicle>(aml->GetSym(hGTASA, "_Z17FindPlayerVehicleib"));
    CPedType_SetAcquaintance  = reinterpret_cast<fnSetAcquaintance>(aml->GetSym(hGTASA, "_ZN8CPedType15SetAcquaintanceEi8ePedTypei"));
    CPed_GiveWeapon           = reinterpret_cast<fnGiveWeapon>(aml->GetSym(hGTASA, "_ZN4CPed10GiveWeaponE11eWeaponTypejb"));
    CPed_SetCurrentWeapon     = reinterpret_cast<fnSetCurrentWeapon>(aml->GetSym(hGTASA, "_ZN4CPed16SetCurrentWeaponE11eWeaponType"));
    CWeaponInfo_GetWeaponInfo = reinterpret_cast<fnGetWeaponInfo>(aml->GetSym(hGTASA, "_ZN11CWeaponInfo13GetWeaponInfoE11eWeaponTypea"));

    void* symCopProcess  = aml->GetSym(hGTASA, "_ZN7CCopPed14ProcessControlEv");
    void* symGameProcess = aml->GetSym(hGTASA, "_ZN5CGame7ProcessEv");

    if (symCopProcess)
    {
        HOOK(CCopPed_ProcessControl, symCopProcess);
        logger->Info("Hook CCopPed::ProcessControl ativado!");
    }
    else
    {
        logger->Error("Simbolo CCopPed::ProcessControl nao encontrado.");
    }

    if (symGameProcess)
    {
        HOOK(CGame_Process, symGameProcess);
        logger->Info("Hook CGame::Process ativado!");
    }
    else
    {
        logger->Error("Simbolo CGame::Process nao encontrado.");
    }

    ApplyPoliceAlliesHostility();
    UpgradePoliceWeapons();
    logger->Info("SmartPoliceAML carregado com sucesso!");
}
