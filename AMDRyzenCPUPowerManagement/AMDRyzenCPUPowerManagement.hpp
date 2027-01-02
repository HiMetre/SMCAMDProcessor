#ifndef AMDRyzenCPUPowerManagement_h
#define AMDRyzenCPUPowerManagement_h

//Support for macOS 10.13
#include "Headers/LegacyHeaders/LegacyIOService.h"

#include <math.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOTimerEventSource.h>


#include <i386/proc_reg.h>
#include <libkern/libkern.h>


#include <Headers/kern_efi.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_cpu.hpp>
#include <Headers/kern_time.hpp>


//#include <Headers/kern_api.hpp>
#define LILU_CUSTOM_KMOD_INIT
#define LILU_CUSTOM_IOKIT_INIT
#include <Headers/plugin_start.hpp>
#include "symresolver/kernel_resolver.h"

#include "SuperIO/ISSuperIONCT668X.hpp"
#include "SuperIO/ISSuperIONCT67XXFamily.hpp"
#include "SuperIO/ISSuperIOIT86XXEFamily.hpp"

#include "Headers/pmRyzenSymbolTable.h"

#include <i386/cpuid.h>

#define OC_OEM_VENDOR_VARIABLE_NAME        u"oem-vendor"
#define OC_OEM_BOARD_VARIABLE_NAME         u"oem-board"

#define BASEBOARD_STRING_MAX 64

#define kNrOfPowerStates 2
#define kIOPMPowerOff 0

extern "C" {
#include "pmAMDRyzen.h"

#include "Headers/osfmk/i386/pmCPU.h"
#include "Headers/osfmk/i386/cpu_topology.h"
    

int cpu_number(void);
void mp_rendezvous_no_intrs(void (*action_func)(void *), void *arg);

void mp_rendezvous(void (*setup_func)(void *),
                  void (*action_func)(void *),
                  void (*teardown_func)(void *),
                  void *arg);

void i386_deactivate_cpu(void);
//    int wrmsr_carefully(uint32_t msr, uint64_t val);


void pmRyzen_wrmsr_safe(void *, uint32_t, uint64_t);
uint64_t pmRyzen_rdmsr_safe(void *, uint32_t);



extern pmRyzen_symtable_t pmRyzen_symtable;
};


/**
 * Offset table: https://github.com/torvalds/linux/blob/master/drivers/hwmon/k10temp.c#L78
 */
typedef struct tctl_offset {
    uint8_t model;
    char const *id;
    int offset;
} TempOffset;


static IOPMPowerState powerStates[kNrOfPowerStates] = {
   {1, kIOPMPowerOff, kIOPMPowerOff, kIOPMPowerOff, 0, 0, 0, 0, 0, 0, 0, 0},
   {1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}
};


class AMDRyzenCPUPowerManagement : public IOService {
    OSDeclareDefaultStructors(AMDRyzenCPUPowerManagement)
    
public:
    
    char kMODULE_VERSION[12]{};
    
    /**
     *  MSRs supported by AMD 17h CPU from:
     *  https://github.com/LibreHardwareMonitor/LibreHardwareMonitor/blob/master/LibreHardwareMonitorLib/Hardware/Cpu/Amd17Cpu.cs
     * and
     * Processor Programming Reference for AMD 17h CPU,
     *
     */
    
    static constexpr uint32_t kCOFVID_STATUS = 0xC0010071;
    static constexpr uint32_t k17H_M01H_SVI = 0x0005A000;
    static constexpr uint32_t kF17H_M01H_THM_TCON_CUR_TMP = 0x00059800;
    static constexpr uint32_t kF17H_M70H_CCD1_TEMP = 0x00059954;
    static constexpr uint32_t kF17H_TEMP_OFFSET_FLAG = 0x80000;
    static constexpr uint32_t kF18H_TEMP_OFFSET_FLAG = 0x60000;
    static constexpr uint8_t kFAMILY_17H_PCI_CONTROL_REGISTER = 0x60;
    static constexpr uint32_t kMSR_HWCR = 0xC0010015;
    static constexpr uint32_t kMSR_CORE_ENERGY_STAT = 0xC001029A;
    static constexpr uint32_t kMSR_HARDWARE_PSTATE_STATUS = 0xC0010293;
    static constexpr uint32_t kMSR_PKG_ENERGY_STAT = 0xC001029B;
    static constexpr uint32_t kMSR_PSTATE_0 = 0xC0010064;
    static constexpr uint32_t kMSR_PSTATE_LEN = 8;
    static constexpr uint32_t kMSR_PSTATE_STAT = 0xC0010063;
    static constexpr uint32_t kMSR_PSTATE_CTL = 0xC0010062;
    static constexpr uint32_t kMSR_RAPL_PWR_UNIT = 0xC0010299;
    static constexpr uint32_t kMSR_MPERF = 0x000000E7;
    static constexpr uint32_t kMSR_APERF = 0x000000E8;
    static constexpr uint32_t kMSR_PERF_CTL_0 = 0xC0010000;
    static constexpr uint32_t kMSR_PERF_CTR_0 = 0xC0010004;
    static constexpr uint32_t kMSR_PERF_IRPC = 0xC00000E9;
    static constexpr uint32_t kMSR_CSTATE_ADDR = 0xC0010073;
    static constexpr uint32_t kMSR_AMD_CPPC_CAP1 = 0xC00102B0;
    static constexpr uint32_t kMSR_AMD_CPPC_ENABLE = 0xC00102B1;
    static constexpr uint32_t kMSR_AMD_CPPC_CAP2 = 0xC00102B2;
    static constexpr uint32_t kMSR_AMD_CPPC_REQ = 0xC00102B3;
    static constexpr uint32_t kMSR_AMD_CPPC_STATUS = 0xC00102B4;

    // AMD SMU v12.0 (Renoir / Lucienne / Cezanne) driver MP1 mailbox (C2PMSG_66/90/82)
    // Used by Linux amdgpu smu_v12_0_ppsmc.h and NootedRed (matches PPSMC_MSG_SetHardMinGfxClk = 0x31)
    static constexpr uint32_t kSMU_MP1_C2PMSG_CMD       = 0x03B10A08;
    static constexpr uint32_t kSMU_MP1_C2PMSG_RSP       = 0x03B10A68;
    static constexpr uint32_t kSMU_MP1_C2PMSG_ARG       = 0x03B10A48;
    static constexpr uint32_t kSMU_MSG_GetSmuVersion      = 0x02;
    static constexpr uint32_t kSMU_MSG_SetWorkloadMask    = 0x15;
    static constexpr uint32_t kSMU_MSG_GetGfxclkFrequency = 0x2A;
    static constexpr uint32_t kSMU_MSG_SetSoftMaxGfxClk   = 0x30;
    static constexpr uint32_t kSMU_MSG_SetHardMinGfxClk   = 0x31;
    static constexpr uint32_t kSMU_RSP_OK                 = 0x01;
    static constexpr uint32_t kGFXCLK_MIN_FLOOR_MHZ       = 400;
    static constexpr uint32_t kGFXCLK_MAX_FLOOR_MHZ       = 2000;
    static constexpr uint32_t kGFXCLK_AUTO_DEFAULT_MAX    = 2000;
    static constexpr uint32_t kGFXCLK_AUTO_POLL_MS        = 500;
    static constexpr uint8_t  kGFXCLK_SMU_READ_DIVIDER    = 4; // 2.0s between telemetry SMU reads
    
    
//    static constexpr uint32_t EF = 0x88;
    
    static constexpr uint32_t kEFI_VARIABLE_NON_VOLATILE = 0x00000001;
    static constexpr uint32_t kEFI_VARIABLE_BOOTSERVICE_ACCESS = 0x00000002;
    static constexpr uint32_t kEFI_VARIABLE_RUNTIME_ACCESS = 0x00000004;
    
    

    virtual bool init(OSDictionary *dictionary = 0) override;
    virtual void free(void) override;
    
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    
    virtual IOReturn setPowerState(unsigned long powerStateOrdinal, IOService* whatDevice) override;
    
    void fetchOEMBaseBoardInfo();

    bool read_msr(uint32_t addr, uint64_t *value);
    bool write_msr(uint32_t addr, uint64_t value);
    
    
    void updateClockSpeed(uint8_t physical);
    void calculateEffectiveFrequency(uint8_t physical);
    void updateInstructionDelta(uint8_t physical);
    void applyPowerControl();
    
    void setCPBState(bool enabled);
    bool getCPBState();
    
#define HF_TEMP_SAMPLE_SECS 3
#define HF_TEMP_SAMPLE_FREQ 2
#define HF_TEMP_SAMPLE_LEN (HF_TEMP_SAMPLE_SECS * HF_TEMP_SAMPLE_FREQ)
#define HF_TEMP_SAMPLE_LENREP (1.0f / (float)HF_TEMP_SAMPLE_LEN)
#define HF_TEMP_SAMPLE_REP (1.0f / (float)HF_TEMP_SAMPLE_FREQ)
#define HF_TEMP_SAMPLE_PERIOD (int)(HF_TEMP_SAMPLE_REP * 1000.0)
    inline float getPackageTemp();
    void updatePackageTemp();
    
    void updatePackageEnergy();
    
    void registerRequest();
    
    void dumpPstate();
    void writePstate(const uint64_t *buf);
    
    bool initSuperIO(uint16_t* chipIntel);
    
    uint32_t getPMPStateLimit();
    void setPMPStateLimit(uint32_t);
    
    uint32_t getHPcpus();

    bool probeCPPC();
    bool enableAndApplyCPPC();
    bool applyCPPCRequest();
    bool applyCPPCOnCurrentCore(bool writeEnable);
    bool setCPPCParams(uint8_t epp, uint8_t maxPerf, uint8_t minPerf, uint8_t desPerf);
    void setCPPCLpm(bool enabled);
    void publishCPPCProperties();
    static bool isValidCPPCCap1(uint64_t cap1);

    uint32_t smnRead32(uint32_t addr);
    void smnWrite32(uint32_t addr, uint32_t val);
    bool sendSmuMp1Msg(uint32_t msg, uint32_t arg, uint32_t *outArg, uint32_t *outRsp);
    bool probeGFXClk();
    bool readCurrentGfxClk(uint32_t *outMHz);
    bool setMinGfxClk(uint32_t mhz);
    bool applyGfxClkFloor(uint32_t mhz);
    bool applyGfxClkCeiling(uint32_t mhz);
    bool setGfxWorkloadMask(uint32_t mask);
    bool setGfxAutoConfig(bool enabled, uint32_t maxMHz);
    bool readGpuActivityPct(uint32_t *outPct);
    void updateGFXClkAuto();
    void startGFXClkTimer();
    void publishGFXClkProperties();
    
    uint32_t totalNumberOfPhysicalCores;
    uint32_t totalNumberOfLogicalCores;
    
    uint8_t cpuFamily;
    uint8_t cpuModel;
    uint8_t cpuSupportedByCurrentVersion;
    
    //Cache size in KB
    uint32_t cpuCacheL1_perCore;
    uint32_t cpuCacheL2_perCore;
    uint32_t cpuCacheL3;
    
    char boardVender[BASEBOARD_STRING_MAX]{};
    char boardName[BASEBOARD_STRING_MAX]{};
    bool boardInfoValid = false;
    
    
    /**
     *  Hard allocate space for cached readings.
     */
    float effFreq_perCore[CPUInfo::MaxCpus] {};
    float PACKAGE_TEMPERATURE_perPackage[CPUInfo::MaxCpus];
    
    uint64_t lastMPERF_perCore[CPUInfo::MaxCpus];
    uint64_t lastAPERF_perCore[CPUInfo::MaxCpus];
    uint64_t deltaMPERF_perCore[CPUInfo::MaxCpus];
    
//    uint64_t lastAPERF_PerCore[CPUInfo::MaxCpus];
    
    uint64_t instructionDelta_perCore[CPUInfo::MaxCpus];
    uint64_t lastInstructionDelta_perCore[CPUInfo::MaxCpus];
    
    float loadIndex_perCore[CPUInfo::MaxCpus];
    
    float PStateStepUpRatio = 0.36;
    float PStateStepDownRatio = 0.05;
    
    uint8_t PStateCur_perCore[CPUInfo::MaxCpus];
    uint8_t PStateCtl = 0;
    uint64_t PStateDef_perCore[8];
    uint8_t PStateEnabledLen = 0;
    float PStateDefClock_perCore[8];
    bool cpbSupported;
    
    
    uint64_t lastUpdateTime;
    uint64_t lastUpdateEnergyValue;
    
    double uniPackageEnergy;
    
    bool disablePrivilegeCheck = false;
    uint16_t savedSMCChipIntel = 0;
    uint16_t kextloadAlerts = 0;

    kern_return_t (*kunc_alert)(int,unsigned,const char*,const char*,const char*,
                                const char*,const char*,const char*,const char*,const char*,unsigned*) {nullptr};
    
    
    ISSuperIOSMCFamily *superIO{nullptr};
    
private:
    IOWorkLoop *workLoop;
    IOTimerEventSource *timerEvent_main;
    IOTimerEventSource *timerEvent_tempe;
    
    bool serviceInitialized = false;
    
    uint32_t updateTimeInterval = 1000;
    uint32_t actualUpdateTimeInterval = 1;
    uint32_t timeOfLastUpdate = 0;
    uint32_t estimatedRequestTimeInterval = 0;
    uint32_t timeOfLastMissedRequest = 0;
    
    int tempNextSample = 0;
    float tempSamples[HF_TEMP_SAMPLE_LEN];
    float tempOffset = 0;
    double pwrTimeUnit = 0;
    double pwrEnergyUnit = 0;
    uint64_t pwrLastTSC = 0;
    
    uint64_t xnuTSCFreq = 1;
    int (*wrmsr_carefully)(uint32_t, uint32_t, uint32_t) {nullptr};
    processor_t(*cpu_to_processor)(int);
    kern_return_t(*processor_shutdown)(processor_t);
    kern_return_t(*processor_startup)(processor_t);
    
    CPUInfo::CpuTopology cpuTopology {};
    
    IOPCIDevice *fIOPCIDevice;
    
    KernelPatcher *liluKernelPatcher;
    
    bool getPCIService();
    bool wentToSleep;
    
    void initWorkLoop();
    void stopWorkLoop();
    void resumeWorkLoop();

public:
    // Appended at the end of the class to preserve exact 0.7.2 ABI field offsets
    // for dependent kexts such as SMCAMDProcessor.kext.
    bool cppcSupported = false;
    bool cppcRequested = false;
    bool cppcCapValid = false;
    bool cppcActive = false;
    bool cppcLpmEnabled = false;
    uint8_t cppcDefaultEpp = 0x80;
    uint8_t cppcEpp = 0x80;
    uint8_t cppcMaxPerf = 0; // 0 = per-core highest_perf
    uint8_t cppcMinPerf = 0; // 0 = per-core lowest_perf
    uint8_t cppcDesPerf = 0; // 0 = hardware autonomous EPP mode
    uint8_t cppcBootLowest = 0;
    uint8_t cppcBootLowestNonlinear = 0;
    uint8_t cppcBootNominal = 0;
    uint8_t cppcBootHighest = 0;
    uint64_t cppcCap1_perCpu[XNU_MAX_CPU] {};
    uint64_t cppcReq_perCpu[XNU_MAX_CPU] {};
    uint64_t cppcEnableRaw = 0;
    uint64_t cppcStatusRaw = 0;
    bool needsWakeRestore = false;
    uint8_t wakeCpbStage = 0;
    uint32_t cppcWakeRestoreCount = 0;

    // Appended at the end to preserve ABI offsets for dependent kexts
    IOLock *smuLock = nullptr;
    bool gfxClkSupported = false;
    uint32_t gfxClkMinMHz = kGFXCLK_MIN_FLOOR_MHZ;
    uint32_t gfxClkSmuVersion = 0;
    uint32_t gfxClkLastResult = 0;

    // Real-time GFXCLK telemetry and IOAccelerator-linked auto-boost governor
    IOTimerEventSource *timerEvent_gfx = nullptr;
    IOService *gpuAccel = nullptr;
    bool gfxClkAutoEnabled = true;
    uint32_t gfxClkBaseMinMHz = kGFXCLK_MIN_FLOOR_MHZ;
    uint32_t gfxClkAutoMaxMHz = kGFXCLK_AUTO_DEFAULT_MAX;
    uint32_t gfxClkCurrentMHz = 0;
    uint32_t gfxClkBusyPct = 0;
    uint32_t gfxClkWorkloadMask = 0;
    uint8_t gfxClkHighTicks = 0;
    uint8_t gfxClkLowTicks = 0;
    uint8_t gfxClkProbeCooldown = 0;
    uint8_t gfxClkPubDivider = 0;
    uint8_t gfxClkReadDivider = 0;
};
#endif
