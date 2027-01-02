#include "AMDRyzenCPUPowerManagement.hpp"
#include <string.h>

OSDefineMetaClassAndStructors(AMDRyzenCPUPowerManagement, IOService);

#define TCTL_OFFSET_TABLE_LEN 6
static constexpr const struct tctl_offset tctl_offset_table[] = {
    { 0x17, "AMD Ryzen 5 1600X", 20 },
    { 0x17, "AMD Ryzen 7 1700X", 20 },
    { 0x17, "AMD Ryzen 7 1800X", 20 },
    { 0x17, "AMD Ryzen 7 2700X", 10 },
    { 0x17, "AMD Ryzen Threadripper 19", 27 }, /* 19{00,20,50}X */
    { 0x17, "AMD Ryzen Threadripper 29", 27 }, /* 29{20,50,70,90}[W]X */
};

bool ADDPR(debugEnabled) = false;
uint32_t ADDPR(debugPrintDelay) = 0;


extern "C"{
void pmRyzen_wrmsr_safe(void *handle, uint32_t addr, uint64_t value){
    static_cast<AMDRyzenCPUPowerManagement*>(handle)->write_msr(addr, value);
}

uint64_t pmRyzen_rdmsr_safe(void *handle, uint32_t addr){
    uint64_t v = 0;
    static_cast<AMDRyzenCPUPowerManagement*>(handle)->read_msr(addr, &v);
    return v;
}

pmRyzen_symtable_t pmRyzen_symtable={0};
uint8_t pmRyzen_symtable_ready = 0;

}


bool AMDRyzenCPUPowerManagement::init(OSDictionary *dictionary){
//    strcpy((char*)kMODULE_VERSION, xStringify(MODULE_VERSION), (uint32_t)strlen(xStringify(MODULE_VERSION)));
    IOLog("AMDCPUSupport v%s, init\n", xStringify(MODULE_VERSION));
    
    IOLog("AMDCPUSupport::enter dlinking..\n");
    
    pmRyzen_symtable_ready = 0;
    
retry:
    find_mach_header_addr(getKernelVersion() >= KernelVersion::BigSur);
    pmRyzen_symtable._wrmsr_carefully = lookup_symbol("_wrmsr_carefully");
    
    if(!pmRyzen_symtable._wrmsr_carefully){
        kextloadAlerts++;
        IOSleep(2);
        goto retry;
    }
    
    
    pmRyzen_symtable._KUNCUserNotificationDisplayAlert = lookup_symbol("_KUNCUserNotificationDisplayAlert");
    pmRyzen_symtable._cpu_to_processor = lookup_symbol("_cpu_to_processor");
    pmRyzen_symtable._tscFreq = lookup_symbol("_tscFreq");
    pmRyzen_symtable._pmDispatch = lookup_symbol("_pmDispatch");
    pmRyzen_symtable._pmUnRegister = lookup_symbol("_pmUnRegister");
    pmRyzen_symtable._cpu_NMI_interrupt = lookup_symbol("_cpu_NMI_interrupt");
    pmRyzen_symtable._NMIPI_enable = lookup_symbol("_NMIPI_enable");
    pmRyzen_symtable._i386_cpu_IPI = lookup_symbol("_i386_cpu_IPI");
    pmRyzen_symtable_ready = 1;
    IOLog("AMDCPUSupport::enter link finished.\n");
    return IOService::init(dictionary);
}

void AMDRyzenCPUPowerManagement::free(){
    if (smuLock) {
        IOLockFree(smuLock);
        smuLock = nullptr;
    }
    IOService::free();
}


bool AMDRyzenCPUPowerManagement::getPCIService(){
    
    
    OSDictionary *matching_dict = serviceMatching("IOPCIDevice");
    if(!matching_dict){
        IOLog("AMDCPUSupport::getPCIService: serviceMatching unable to generate matching dictonary.\n");
        return false;
    }
    
    //Wait for PCI services to init.
    waitForMatchingService(matching_dict);
    
    OSIterator *service_iter = getMatchingServices(matching_dict);
    IOPCIDevice *service = 0;
    
    if(!service_iter){
        IOLog("AMDCPUSupport::getPCIService: unable to find a matching IOPCIDevice.\n");
        return false;
    }
    
    while (true){
        OSObject *obj = service_iter->getNextObject();
        if(!obj) break;
        
        service = OSDynamicCast(IOPCIDevice, obj);
        break;
    }
    
    if(!service){
        IOLog("AMDCPUSupport::getPCIService: unable to get IOPCIDevice on host system.\n");
        return false;
    }
    
    IOLog("AMDCPUSupport::getPCIService: succeed!\n");
    fIOPCIDevice = service;
    
    return true;
}

void AMDRyzenCPUPowerManagement::initWorkLoop() {
    IOLog("AMDCPUSupport::startWorkLoop setting up timer");
    
    timerEvent_main = IOTimerEventSource::timerEventSource(this, [](OSObject *object, IOTimerEventSource *sender) {
        AMDRyzenCPUPowerManagement *provider = OSDynamicCast(AMDRyzenCPUPowerManagement, object);

        //Run initialization
        if(!provider->serviceInitialized){
            IOLog("AMDCPUSupport::startWorkLoop initialize service");
            
            //Disable interrupts and sync all processor cores.
            mp_rendezvous_no_intrs([](void *obj) {
                auto provider = static_cast<AMDRyzenCPUPowerManagement*>(obj);
                
                provider->write_msr(kMSR_CSTATE_ADDR, 0xf0);
                
//                uint64_t val = 0;
//                provider->read_msr(0xC0010292, &val);
//                provider->write_msr(0xC0010292, val | ((uint64_t)1 << 32));
//
//                provider->read_msr(0xC0010296, &val);
//                provider->write_msr(0xC0010296, val | (1 << 22) | (1 << 14) | (1 << 6));

                uint64_t hwConfig;
                if(!provider->read_msr(kMSR_HWCR, &hwConfig)) {
                    IOLog("AMDCPUSupport::startWorkLoop: failed to read HWCR\n");
                    return;
                }

                hwConfig |= (1ULL << 30);
                provider->write_msr(kMSR_HWCR, hwConfig);


                uint32_t cpu_num = cpu_number();

                //Read PStateDef generated by EFI.
                if(pmRyzen_cpu_is_master(cpu_num))
                    provider->dumpPstate();

                if(provider->cppcActive) {
                    if (provider->needsWakeRestore) {
                        provider->write_msr(kMSR_PSTATE_CTL, 0);
                    }
                    provider->applyCPPCOnCurrentCore(true);
                }

                if(!pmRyzen_cpu_primary_in_core(cpu_num)) return;
                uint8_t physical = pmRyzen_cpu_phys_num(cpu_num);


                //Init performance frequency counter.
                uint64_t APERF, MPERF;
                if(!provider->read_msr(kMSR_APERF, &APERF) || !provider->read_msr(kMSR_MPERF, &MPERF)) {
                    IOLog("AMDCPUSupport::startWorkLoop: failed to read APERF/MPERF\n");
                    return;
                }

                provider->lastAPERF_perCore[physical] = APERF;
                provider->lastMPERF_perCore[physical] = MPERF;

            }, provider);
            
            //Make all cores P0 state by default.
            provider->PStateCtl = 0;
            bool doWakeCpbReset = provider->needsWakeRestore && provider->cpbSupported && provider->getCPBState();
            provider->needsWakeRestore = false;

            if(provider->cppcSupported)
                provider->publishCPPCProperties();
            
            provider->serviceInitialized = true;
            if (doWakeCpbReset) {
                provider->wakeCpbStage = 1;
                // Wait 2000ms so shared-SMU APU drivers (e.g. ATY,RadeonFramebuffer taking
                // 500-600ms on deep S3 wake) finish resuming before re-arming CPB.
                provider->timerEvent_main->setTimeoutMS(2000);
            } else {
                provider->wakeCpbStage = 0;
                provider->timerEvent_main->setTimeoutMS(1);
            }
            return;
        }

        // Non-blocking S3 wake CPB re-arm: AMD Cezanne/Zen3 SMU samples HWCR.CpbDis
        // on a multi-ms tick, so hold CpbDis=1 for 150ms then restore 0.
        if (provider->wakeCpbStage == 1) {
            provider->setCPBState(false);
            provider->wakeCpbStage = 2;
            provider->timerEvent_main->setTimeoutMS(150);
            return;
        }
        if (provider->wakeCpbStage == 2) {
            provider->setCPBState(true);
            provider->wakeCpbStage = 0;
            provider->cppcWakeRestoreCount++;
            if (provider->cppcActive) {
                provider->applyCPPCRequest();
            } else {
                provider->publishCPPCProperties();
            }
            if (provider->gfxClkSupported) {
                if (provider->gfxClkAutoMaxMHz < kGFXCLK_MAX_FLOOR_MHZ) {
                    provider->applyGfxClkCeiling(provider->gfxClkAutoMaxMHz);
                }
                uint32_t restoreMHz = provider->gfxClkBaseMinMHz;
                if (restoreMHz > kGFXCLK_MIN_FLOOR_MHZ) {
                    provider->applyGfxClkFloor(min(restoreMHz, provider->gfxClkAutoMaxMHz));
                } else {
                    provider->gfxClkMinMHz = kGFXCLK_MIN_FLOOR_MHZ;
                }
                provider->gfxClkHighTicks = 0;
                provider->gfxClkLowTicks = 0;
                provider->gfxClkReadDivider = 0;
                if (provider->timerEvent_gfx && provider->gfxClkAutoEnabled) {
                    provider->timerEvent_gfx->setTimeoutMS(kGFXCLK_AUTO_POLL_MS);
                }
            }
            provider->timerEvent_main->setTimeoutMS(50);
            return;
        }
        
        
        mp_rendezvous_no_intrs([](void *obj) {
            auto provider = static_cast<AMDRyzenCPUPowerManagement*>(obj);
            uint32_t cpu_num = cpu_number();

            provider->updateInstructionDelta(cpu_num);

            // Ignore hyper-threaded cores
            if(!pmRyzen_cpu_primary_in_core(cpu_num)) return;
            uint8_t physical = pmRyzen_cpu_phys_num(cpu_num);


            provider->calculateEffectiveFrequency(physical);

        }, provider);
        
        //Read stats from package.
        provider->updatePackageTemp();
        provider->updatePackageEnergy();
        

        
        uint32_t now = uint32_t(getCurrentTimeNs() / 1000000); //ms
        uint32_t newInt = max(now - provider->timeOfLastMissedRequest,
                              provider->estimatedRequestTimeInterval);

        provider->actualUpdateTimeInterval = now - provider->timeOfLastUpdate;
        provider->timeOfLastUpdate = now;
        provider->updateTimeInterval = min(1200, max(50, newInt));
        
        provider->timerEvent_main->setTimeoutMS(provider->updateTimeInterval);

//        IOLog("fpp %d %d %.4f.\n", HF_TEMP_SAMPLE_FREQ, HF_TEMP_SAMPLE_PERIOD, (float)HF_TEMP_SAMPLE_REP);
        
    });
    
//    tempSamplePeriod = (int)((1.0f / (float)HF_TEMP_SAMPLE_FREQ) * 1000);
    float fillT = getPackageTemp();
    tempNextSample = 0;
    for (int i = 0; i < HF_TEMP_SAMPLE_LEN; i++) tempSamples[i] = fillT;
    
    timerEvent_tempe = IOTimerEventSource::timerEventSource(this, [](OSObject *object, IOTimerEventSource *sender) {
        AMDRyzenCPUPowerManagement *provider = OSDynamicCast(AMDRyzenCPUPowerManagement, object);
        
        int next_samp = provider->tempNextSample;
        float t = provider->getPackageTemp();
        provider->tempSamples[next_samp] = t;
        provider->tempNextSample = (next_samp + 1) % HF_TEMP_SAMPLE_LEN;
        
        sender->setTimeoutMS(HF_TEMP_SAMPLE_PERIOD);
    });
    
    registerService();
    
    lastUpdateTime = getCurrentTimeNs();
    pwrLastTSC = rdtsc64();
    workLoop->addEventSource(timerEvent_main);
    workLoop->addEventSource(timerEvent_tempe);
    timerEvent_main->setTimeoutMS(1);
    timerEvent_tempe->setTimeoutMS(HF_TEMP_SAMPLE_PERIOD);
}

void AMDRyzenCPUPowerManagement::stopWorkLoop() {
//    IOLog("AMDCPUSupport::startWorkLoop stopping timer");

    workLoop->disableAllEventSources();
    if (wakeCpbStage == 2) {
        // Never enter sleep with CPB left disabled if sleep interrupts the 150ms window.
        setCPBState(true);
    }
    serviceInitialized = false;
    wakeCpbStage = 0;
    gfxClkHighTicks = 0;
    gfxClkLowTicks = 0;
    gfxClkReadDivider = 0;
    if (timerEvent_gfx) {
        timerEvent_gfx->cancelTimeout();
    }
}

void AMDRyzenCPUPowerManagement::resumeWorkLoop() {
    workLoop->enableAllEventSources();
    if (timerEvent_main) {
        timerEvent_main->setTimeoutMS(50);
    }
    if (timerEvent_tempe) {
        timerEvent_tempe->setTimeoutMS(HF_TEMP_SAMPLE_PERIOD);
    }
}

bool AMDRyzenCPUPowerManagement::start(IOService *provider){
    
    bool success = IOService::start(provider);
    if(!success){
        IOLog("AMDCPUSupport::start failed to start. :(\n");
        return false;
    }
    
    disablePrivilegeCheck = checkKernelArgument("-amdpnopchk");
    
    uint32_t cpuid_eax = 0;
    uint32_t cpuid_ebx = 0;
    uint32_t cpuid_ecx = 0;
    uint32_t cpuid_edx = 0;
    CPUInfo::getCpuid(0, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    IOLog("AMDCPUSupport::start got CPUID: %X %X %X %X\n", cpuid_eax, cpuid_ebx, cpuid_ecx, cpuid_edx);
    
    if(cpuid_ebx != CPUInfo::signature_AMD_ebx
       || cpuid_ecx != CPUInfo::signature_AMD_ecx
       || cpuid_edx != CPUInfo::signature_AMD_edx){
        IOLog("AMDCPUSupport::start no AMD signature detected, failing..\n");
        
        return false;
    }
    
    CPUInfo::getCpuid(1, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    cpuFamily = ((cpuid_eax >> 20) & 0xff) + ((cpuid_eax >> 8) & 0xf);
    cpuModel = (((cpuid_eax >> 16) & 0xf) << 4) | ((cpuid_eax >> 4) & 0xf);
    
    //Only 17h Family are supported offically by now.
    // EDIT: add check bypass for 19h Zen 3/4 and 1Ah Zen 5 processors
    cpuSupportedByCurrentVersion = (cpuFamily == 0x17 || cpuFamily == 0x19 || cpuFamily == 0x1A)? 1 : 0;
    IOLog("AMDCPUSupport::start Family %02Xh, Model %02Xh\n", cpuFamily, cpuModel);
    
    CPUInfo::getCpuid(0x80000005, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    cpuCacheL1_perCore = (cpuid_ecx >> 24) + (cpuid_edx >> 24);
    
    
    CPUInfo::getCpuid(0x80000006, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    cpuCacheL2_perCore = (cpuid_ecx >> 16);
    cpuCacheL3 = (cpuid_edx >> 18) * 512;
    IOLog("AMDCPUSupport::start L1: %u, L2: %u, L3: %u\n",
          cpuCacheL1_perCore, cpuCacheL2_perCore, cpuCacheL3);
    
    
    CPUInfo::getCpuid(0x80000007, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    cpbSupported = (cpuid_edx >> 9) & 0x1;

    CPUInfo::getCpuid(0x80000008, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    cppcSupported = ((cpuid_ebx >> 27) & 0x1) != 0;
    cppcRequested = checkKernelArgument("-amdcppc");
    {
        uint32_t argVal = 0;
        if (PE_parse_boot_argn("amdcppc_epp", &argVal, sizeof(argVal))) {
            cppcDefaultEpp = (uint8_t)min(argVal, 255U);
            cppcEpp = cppcDefaultEpp;
        }
        if (PE_parse_boot_argn("amdcppc_max", &argVal, sizeof(argVal))) {
            cppcMaxPerf = (uint8_t)min(argVal, 255U);
        }
        if (PE_parse_boot_argn("amdcppc_min", &argVal, sizeof(argVal))) {
            cppcMinPerf = (uint8_t)min(argVal, 255U);
        }
        if (PE_parse_boot_argn("amdcppc_des", &argVal, sizeof(argVal))) {
            cppcDesPerf = (uint8_t)min(argVal, 255U);
        }
    }
    IOLog("AMDCPUSupport::start CPPC MSR supported=%d requested=%d epp=0x%02X max=%u min=%u des=%u\n",
          cppcSupported ? 1 : 0, cppcRequested ? 1 : 0, cppcEpp, cppcMaxPerf, cppcMinPerf, cppcDesPerf);

    
    CPUInfo::getCpuid(0x00000005, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    IOLog("AMDCPUSupport::start CPUID MWait: %X %X %X %X\n", cpuid_eax, cpuid_ebx, cpuid_ecx, cpuid_edx);
    
    uint32_t nameString[12]{};
    CPUInfo::getCpuid(0x80000002, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    nameString[0] = cpuid_eax; nameString[1] = cpuid_ebx; nameString[2] = cpuid_ecx; nameString[3] = cpuid_edx;
    CPUInfo::getCpuid(0x80000003, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    nameString[4] = cpuid_eax; nameString[5] = cpuid_ebx; nameString[6] = cpuid_ecx; nameString[7] = cpuid_edx;
    CPUInfo::getCpuid(0x80000004, 0, &cpuid_eax, &cpuid_ebx, &cpuid_ecx, &cpuid_edx);
    nameString[8] = cpuid_eax; nameString[9] = cpuid_ebx; nameString[10] = cpuid_ecx; nameString[11] = cpuid_edx;
    
    IOLog("AMDCPUSupport::start Processor: %s))\n", (char*)nameString);
    
    //Check tctl temperature offset
    for(int i = 0; i < TCTL_OFFSET_TABLE_LEN; i++){
        const TempOffset *to = tctl_offset_table + i;
        if(cpuFamily == to->model && strstr((char*)nameString, to->id)){
            
            tempOffset = (float)to->offset;
            break;
        }
    }
    
    uint64_t rapl = 0;
    if (read_msr(kMSR_RAPL_PWR_UNIT, &rapl)) {
        uint8_t timeUnits = (uint8_t)((rapl >> 16) & 0xf);
        uint8_t energyUnits = (uint8_t)((rapl >> 8) & 0x1f);
        pwrTimeUnit = 1.0 / (double)(1ULL << timeUnits);
        pwrEnergyUnit = 1.0 / (double)(1ULL << energyUnits);
    } else {
        IOLog("AMDCPUSupport::start WARN: unable to read RAPL power unit, using defaults\n");
        pwrTimeUnit = 1.0 / (double)(1ULL << 10);
        pwrEnergyUnit = 1.0 / (double)(1ULL << 16);
    }
//    IOLog("a %lld\n", (long long)(pwrTimeUnit * 10000000000));
//    IOLog("b %lld\n", (long long)(pwrEnergyUnit * 10000000000));
    
    fetchOEMBaseBoardInfo();
    
//    if(!CPUInfo::getCpuTopology(cpuTopology)){
//        IOLog("AMDCPUSupport::start unable to get CPU Topology.\n");
//    }
//    IOLog("AMDCPUSupport::start got %hhu CPU(s): Physical Count: %hhu, Logical Count %hhu.\n",
//          cpuTopology.packageCount, cpuTopology.totalPhysical(), cpuTopology.totalLogical());
//
//    totalNumberOfPhysicalCores = cpuTopology.totalPhysical();
//    totalNumberOfLogicalCores = cpuTopology.totalLogical();
    
    
    IOLog("AMDCPUSupport::start trying to init PCI service...\n");
    if(!getPCIService()){
        IOLog("AMDCPUSupport::start no PCI support found, failing...\n");
        return false;
    }
    
//    while (!pmRyzen_symtable_ready) {
//        IOSleep(200);
//    }
    
    void *safe_wrmsr = pmRyzen_symtable._wrmsr_carefully;
    if(!safe_wrmsr){
        IOLog("AMDCPUSupport::start WARN: Can't find _wrmsr_carefully, proceeding with unsafe wrmsr\n");
    } else {
        wrmsr_carefully = (int(*)(uint32_t,uint32_t,uint32_t)) safe_wrmsr;
    }

    void *_kunc_alert = pmRyzen_symtable._KUNCUserNotificationDisplayAlert;
    IOLog("kunc_alert %p\n", kunc_alert);
    if(!_kunc_alert){
        IOLog("AMDCPUSupport::start WARN: Can't find _KUNCUserNotificationDisplayAlert.\n");
    } else {
        kunc_alert =
        (kern_return_t(*)(int,unsigned,const char*,const char*,const char*,
        const char*,const char*,const char*,const char*,const char*,unsigned*))_kunc_alert;
    }

    cpu_to_processor = (processor_t(*)(int))pmRyzen_symtable._cpu_to_processor;

    xnuTSCFreq = *((uint64_t*)pmRyzen_symtable._tscFreq);

    if (cppcSupported) {
        if (probeCPPC() && cppcRequested) {
            if (enableAndApplyCPPC()) {
                cppcActive = true;
                pmRyzen_cppc_enabled = 1;
                IOLog("AMDCPUSupport::start CPPC2 active (highest=%u nominal=%u lowestNL=%u lowest=%u epp=0x%02X)\n",
                      cppcBootHighest, cppcBootNominal, cppcBootLowestNonlinear, cppcBootLowest, cppcEpp);
            } else {
                IOLog("AMDCPUSupport::start CPPC2 enable failed, falling back to legacy P-State\n");
            }
        }
    }

    pmRyzen_init(this);

    totalNumberOfLogicalCores = pmRyzen_num_logi;
    totalNumberOfPhysicalCores = pmRyzen_num_phys;

    IOLog("AMDCPUSupport::start, Physical Count: %u, Logical Count %u.\n",
              totalNumberOfPhysicalCores, totalNumberOfLogicalCores);

    smuLock = IOLockAlloc();
    workLoop = IOWorkLoop::workLoop();
    initWorkLoop();
    publishCPPCProperties();

    gfxClkAutoEnabled = !checkKernelArgument("-noamdgfxauto");
    {
        uint32_t argVal = 0;
        if (PE_parse_boot_argn("amdgfxauto_max", &argVal, sizeof(argVal))) {
            gfxClkAutoMaxMHz = max(kGFXCLK_MIN_FLOOR_MHZ, min(kGFXCLK_MAX_FLOOR_MHZ, argVal));
        }
    }
    if (probeGFXClk()) {
        if (gfxClkAutoMaxMHz < kGFXCLK_MAX_FLOOR_MHZ) {
            applyGfxClkCeiling(gfxClkAutoMaxMHz);
        }
        readCurrentGfxClk(&gfxClkCurrentMHz);
        if (gfxClkAutoEnabled) {
            startGFXClkTimer();
        }
    }
    publishGFXClkProperties();


    PMinit();
    provider->joinPMtree(this);
    registerPowerDriver(this, powerStates, kNrOfPowerStates);

    return success;
}

void AMDRyzenCPUPowerManagement::stop(IOService *provider){
    pmRyzen_stop();
    
    IOLog("AMDCPUSupport stopped\n");
    
    stopWorkLoop();
    if (timerEvent_gfx) {
        timerEvent_gfx->cancelTimeout();
        workLoop->removeEventSource(timerEvent_gfx);
        timerEvent_gfx->release();
        timerEvent_gfx = nullptr;
    }
    if (gpuAccel) {
        gpuAccel->release();
        gpuAccel = nullptr;
    }
    timerEvent_main->cancelTimeout();
    workLoop->removeEventSource(timerEvent_main);
    timerEvent_main->release();
    
    if(superIO){
        for (int i = 0; i < superIO->getNumberOfFans(); i++) {
            superIO->setDefaultFanControl(i);
        }

        delete superIO;
    }

    PMstop();

    IOService::stop(provider);

}

IOReturn AMDRyzenCPUPowerManagement::setPowerState(unsigned long powerStateOrdinal, IOService* provider) {
    if (0 == powerStateOrdinal) {
        // Going to sleep
        IOLog("AMDCPUSupport::setPowerState preparing for sleep\n");
        wentToSleep = true;
        stopWorkLoop();
    } else if (1 == powerStateOrdinal && wentToSleep) {
        // Waking up
        IOLog("AMDCPUSupport::setPowerState preparing for wakeup\n");
        wentToSleep = false;
        needsWakeRestore = true;
        resumeWorkLoop();
    }

    return kIOPMAckImplied;
}

void AMDRyzenCPUPowerManagement::fetchOEMBaseBoardInfo(){
    auto efiRT = EfiRuntimeServices::get();
    uint32_t att = 0;
    uint64_t sizee = BASEBOARD_STRING_MAX;
    uint64_t efistat;
    efistat = efiRT->getVariable(OC_OEM_VENDOR_VARIABLE_NAME, &EfiRuntimeServices::LiluVendorGuid,
                                 &att, &sizee, boardVender);
    
    sizee = BASEBOARD_STRING_MAX;
    efistat = efiRT->getVariable(OC_OEM_BOARD_VARIABLE_NAME, &EfiRuntimeServices::LiluVendorGuid,
                                 &att, &sizee, boardName);
    boardInfoValid = efistat == EFI_SUCCESS;
    IOLog("MB: %s %s\n", boardName, boardVender);
}

bool AMDRyzenCPUPowerManagement::read_msr(uint32_t addr, uint64_t *value){
    
    uint32_t lo, hi;
    //    IOLog("AMDCPUSupport lalala \n");
    int err = rdmsr_carefully(addr, &lo, &hi);
    //    IOLog("AMDCPUSupport rdmsr_carefully %d\n", err);
    
    if(!err) *value = lo | ((uint64_t)hi << 32);
    
    return err == 0;
}

bool AMDRyzenCPUPowerManagement::write_msr(uint32_t addr, uint64_t value){
    if(wrmsr_carefully){
        uint32_t lo = value & 0xffffffff;
        uint32_t hi = value >> 32;
        return (*wrmsr_carefully)(addr, lo, hi) == 0;
    }
    
    //Fall back with unsafe method
    wrmsr64(addr, value);
    
    //If failed, we've already panic and starting reboot. So just return true.
    return true;
}

void AMDRyzenCPUPowerManagement::registerRequest(){
    uint32_t now = (uint32_t)(getCurrentTimeNs() / 1000000);
    
    estimatedRequestTimeInterval = now - timeOfLastMissedRequest;
    timeOfLastMissedRequest = now;
}

void AMDRyzenCPUPowerManagement::updateClockSpeed(uint8_t physical){
    
    uint64_t msr_value_buf = 0;
    if (!read_msr(kMSR_HARDWARE_PSTATE_STATUS, &msr_value_buf)) {
        IOLog("AMDCPUSupport::updateClockSpeed: failed to read MSR 0xC0010293\n");
        return;
    }
    
    //Convert register value to clock speed.
    uint32_t eax = (uint32_t)(msr_value_buf & 0xffffffff);
    
    float clock = 0.0f;
    if (cpuFamily >= 0x1A) {
        clock = (float)(eax & 0xfff) * 5.0f;
    } else {
        // MSRC001_0293: CurCpuDfsId [13:8], CurCpuFid [7:0]
        float curCpuDfsId = (float)((eax >> 8) & 0x3f);
        float curCpuFid = (float)(eax & 0xff);
        clock = (curCpuDfsId > 0.0f) ? (curCpuFid / curCpuDfsId * 200.0f) : 0.0f;
    }
    
    effFreq_perCore[physical] = clock;
}

void AMDRyzenCPUPowerManagement::calculateEffectiveFrequency(uint8_t physical){
    
    uint32_t APERF_lo, APERF_hi;
    uint32_t MPERF_lo, MPERF_hi;
    
    /**
     * The effective frequency interface provides +/- 50MHz accuracy if the following constraints are met:
     * • Effective frequency is read at most one time per millisecond.
     * • When reading or writing Core::X86::Msr::MPERF and Core::X86::Msr::APERF software executes only
     *  MOV instructions, and no more than 3 MOV instructions, between the two RDMSR or WRMSR
     *  instructions.
     * • Core::X86::Msr::MPERF and Core::X86::Msr::APERF are invalid if an overflow occurs.
    */
    __asm__ volatile("movl $0xe8, %%ecx;"
                     "rdmsr;"
                     "movl %%eax, %0;"
                     "movl %%edx, %1;"
                     "movl $0xe7, %%ecx;"
                     "rdmsr;"
                     : "=r"(APERF_lo), "=r"(APERF_hi), "=a"(MPERF_lo), "=d"(MPERF_hi)
                     :
                     : "%ecx"
                    );
    
    uint64_t APERF = APERF_lo | ((uint64_t)APERF_hi << 32);
    uint64_t MPERF = MPERF_lo | ((uint64_t)MPERF_hi << 32);;
        
    uint64_t lastAPERF = lastAPERF_perCore[physical];
    uint64_t lastMPERF = lastMPERF_perCore[physical];
    
    lastAPERF_perCore[physical] = APERF;
    lastMPERF_perCore[physical] = MPERF;
    //If an overflow of either the MPERF or APERF register occurs between read of last MPERF and
    //read of last APERF, the effective frequency calculated in is invalid.
    if(APERF <= lastAPERF || MPERF <= lastMPERF) {
//        IOLog("AMDCPUSupport::calculateEffectiveFrequency: frequency is invalid!!!");
        return;
    }
    
    float freqP0 = PStateDefClock_perCore[0];
    if (freqP0 <= 0.0f) return;
    
    uint64_t deltaAPERF = APERF - lastAPERF;
    float effFreq = ((float)deltaAPERF / (float)(MPERF - lastMPERF)) * freqP0;
    
    effFreq_perCore[physical] = effFreq;
    

}

void AMDRyzenCPUPowerManagement::updateInstructionDelta(uint8_t cpu_num){
    uint64_t insCount;
    
    if(!read_msr(kMSR_PERF_IRPC, &insCount))
        return;
    
    
    //Skip if overflowed
    if(lastInstructionDelta_perCore[cpu_num] > insCount) return;
    
//    uint64_t delta = insCount - lastInstructionDelta_perCore[cpu_num];
    instructionDelta_perCore[cpu_num] = insCount - lastInstructionDelta_perCore[cpu_num];
    
    lastInstructionDelta_perCore[cpu_num] = insCount;
    
    //write_msr(kMSR_PERF_IRPC, 0);
    
    
    //Calculate load index
//    float estimatedInstRet = (effFreq_perCore[cpu_num] * 1000000);
//    estimatedInstRet = estimatedInstRet * (actualUpdateTimeInterval * 0.001);
//    float index = (float)delta / estimatedInstRet;
//
//    float growth = 3200;
//    loadIndex_PerCore[cpu_num] = log10f(min(index,1) * growth) / log10f(growth);
}

void AMDRyzenCPUPowerManagement::applyPowerControl(){
    if (cppcActive) return;
    mp_rendezvous(nullptr, [](void *obj) {
        auto provider = static_cast<AMDRyzenCPUPowerManagement*>(obj);
        provider->write_msr(kMSR_PSTATE_CTL, (uint64_t)(provider->PStateCtl & 0x7));
    }, nullptr, this);
}

void AMDRyzenCPUPowerManagement::setCPBState(bool enabled){
    if(!cpbSupported) return;
    
    uint64_t hwConfig;
    if(!read_msr(kMSR_HWCR, &hwConfig)) {
        IOLog("AMDCPUSupport::setCPBState: failed to read HWCR\n");
        return;
    }
    
    if(enabled){
        hwConfig &= ~(1 << 25);
    } else {
        hwConfig |= (1 << 25);
    }
    
    //A bit hacky but at least works for now.
    void* args[] = {this, &hwConfig};
    
    mp_rendezvous(nullptr, [](void *obj) {
        auto v = static_cast<uint64_t*>(*((uint64_t**)obj+1));
        auto provider = static_cast<AMDRyzenCPUPowerManagement*>(*((AMDRyzenCPUPowerManagement**)obj));
        provider->write_msr(kMSR_HWCR, *v);
    }, nullptr, args);
}

bool AMDRyzenCPUPowerManagement::getCPBState(){
    uint64_t hwConfig;
    if(!read_msr(kMSR_HWCR, &hwConfig)) {
        IOLog("AMDCPUSupport::getCPBState: failed to read HWCR\n");
        return false;
    }
    
    return !((hwConfig >> 25) & 0x1);
}

inline float AMDRyzenCPUPowerManagement::getPackageTemp() {
    if (!fIOPCIDevice) return 0.0f;

    if (smuLock) IOLockLock(smuLock);
    uint32_t temperature = smnRead32((UInt32)kF17H_M01H_THM_TCON_CUR_TMP);
    if (smuLock) IOLockUnlock(smuLock);
    
    
    bool tempOffsetFlag = (temperature & kF17H_TEMP_OFFSET_FLAG) != 0;
    temperature = (temperature >> 21) * 125;
    
    float t = temperature * 0.001f;
    
    t -= tempOffset;
    
    if (tempOffsetFlag)
        t -= 49.0f;
    
    return t;
}

void AMDRyzenCPUPowerManagement::updatePackageTemp(){
    float sum = 0;
    for (int i = 0; i < HF_TEMP_SAMPLE_LEN; i++) sum += tempSamples[i];
    PACKAGE_TEMPERATURE_perPackage[0] = sum * HF_TEMP_SAMPLE_LENREP;
}

void AMDRyzenCPUPowerManagement::updatePackageEnergy(){
    
    uint64_t ctsc = rdtsc64();

    uint64_t msr_value_buf = 0;
    if (!read_msr(kMSR_PKG_ENERGY_STAT, &msr_value_buf))
        return;

    uint32_t energyValue = (uint32_t)(msr_value_buf & 0xffffffff);
    uint32_t energyDelta = energyValue - (uint32_t)lastUpdateEnergyValue;
    if (energyDelta > 0x80000000u) {
        lastUpdateEnergyValue = energyValue;
        pwrLastTSC = ctsc;
        return;
    }

    if (ctsc <= pwrLastTSC || xnuTSCFreq == 0) {
        lastUpdateEnergyValue = energyValue;
        pwrLastTSC = ctsc;
        return;
    }

    double seconds = (double)(ctsc - pwrLastTSC) / (double)(xnuTSCFreq);
    if (seconds > 0.0) {
        uniPackageEnergy = (pwrEnergyUnit * (double)energyDelta) / seconds;
    }

    lastUpdateEnergyValue = energyValue;
    pwrLastTSC = ctsc;
}

void AMDRyzenCPUPowerManagement::dumpPstate(){
    
    uint8_t len = 0;
    for (uint32_t i = 0; i < kMSR_PSTATE_LEN; i++) {
        uint64_t msr_value_buf = 0;
        if (!read_msr(kMSR_PSTATE_0 + i, &msr_value_buf)) {
            IOLog("AMDCPUSupport::dumpPstate: failed to read MSR 0x%X\n", kMSR_PSTATE_0 + i);
            continue;
        }
        
        uint32_t eax = (uint32_t)(msr_value_buf & 0xffffffff);
        
        float clock = 0.0f;
        if (cpuFamily >= 0x1A) {
            clock = (float)(eax & 0xfff) * 5.0f;
        } else {
            // CpuVid [21:14], CpuDfsId [13:8], CpuFid [7:0]
            int curCpuDfsId = (int)((eax >> 8) & 0x3f);
            int curCpuFid = (int)(eax & 0xff);
            clock = (curCpuDfsId > 0) ? ((float)curCpuFid / (float)curCpuDfsId * 200.0f) : 0.0f;
        }
        
        PStateDef_perCore[i] = msr_value_buf;
        PStateDefClock_perCore[i] = clock;
        
        if(msr_value_buf & ((uint64_t)1 << 63)) len++;
    }
    
    PStateEnabledLen = max(PStateEnabledLen, len);
}

void AMDRyzenCPUPowerManagement::writePstate(const uint64_t *buf){
    
    PStateEnabledLen = 0;
    
    //A bit hacky but at least works for now.
    void* args[] = {this, (void*)buf};
    
    
    mp_rendezvous(nullptr, [](void *obj) {
        auto v = static_cast<uint64_t*>(((uint64_t**)obj)[1]);
        auto provider = static_cast<AMDRyzenCPUPowerManagement*>(*((AMDRyzenCPUPowerManagement**)obj));

        for (uint32_t i = 0; i < kMSR_PSTATE_LEN; i++) {
            uint64_t def = v[i];
            
            uint64_t curCpuDfsId = ((def >> 8) & 0x3f);
            uint64_t curCpuFid = (def & 0xff);
            if(!def || !curCpuDfsId || !curCpuFid)
                continue;
            
            provider->write_msr(provider->kMSR_PSTATE_0 + i, def);
            
        }
    
        
        if(!pmRyzen_cpu_is_master(cpu_number())) return;
        provider->dumpPstate();
        
    }, nullptr, args);
        
}

bool AMDRyzenCPUPowerManagement::initSuperIO(uint16_t *chipIntel){
    
    superIO = nullptr;
    if(!superIO) superIO = ISSuperIONCT668X::getDevice(&savedSMCChipIntel);
    if(!superIO) superIO = ISSuperIONCT67XXFamily::getDevice(&savedSMCChipIntel);
    if(!superIO) superIO = ISSuperIOIT86XXEFamily::getDevice(&savedSMCChipIntel);
    
    *chipIntel = savedSMCChipIntel;
    
    return superIO != nullptr;
}

uint32_t AMDRyzenCPUPowerManagement::getPMPStateLimit(){
    return pmRyzen_pstatelimit;
}

void AMDRyzenCPUPowerManagement::setPMPStateLimit(uint32_t state){
    if (cppcActive) {
        if (state == 2) {
            setCPPCLpm(true);
        } else if (state == 1) {
            setCPPCLpm(false);
        }
        return;
    }
    pmRyzen_pstatelimit = min(2, state);
    if(state > 0){
        pmRyzen_PState_reset();
    }
}

bool AMDRyzenCPUPowerManagement::isValidCPPCCap1(uint64_t cap1){
    uint8_t lowest = (uint8_t)(cap1 & 0xFF);
    uint8_t lowestNL = (uint8_t)((cap1 >> 8) & 0xFF);
    uint8_t nominal = (uint8_t)((cap1 >> 16) & 0xFF);
    uint8_t highest = (uint8_t)((cap1 >> 24) & 0xFF);
    return lowest > 0 && lowestNL >= lowest && nominal >= lowestNL && highest >= nominal;
}

bool AMDRyzenCPUPowerManagement::probeCPPC(){
    if (!cppcSupported) return false;

    struct ProbeCtx {
        AMDRyzenCPUPowerManagement *self;
        volatile uint32_t validCores;
        volatile uint32_t invalidCores;
    } ctx = { this, 0, 0 };

    mp_rendezvous_no_intrs([](void *arg) {
        auto *c = static_cast<ProbeCtx*>(arg);
        auto *self = c->self;
        int cn = cpu_number();
        if (cn < 0 || cn >= XNU_MAX_CPU) return;

        uint64_t cap1 = 0;
        if (self->read_msr(kMSR_AMD_CPPC_CAP1, &cap1) && isValidCPPCCap1(cap1)) {
            self->cppcCap1_perCpu[cn] = cap1;
            pmRyzen_cppc_highest[cn] = (uint8_t)((cap1 >> 24) & 0xFF);
            __sync_fetch_and_add(&c->validCores, 1);
            if (cn == 0) {
                uint64_t en = 0, req = 0, st = 0;
                if (self->read_msr(kMSR_AMD_CPPC_ENABLE, &en)) self->cppcEnableRaw = en;
                if (self->read_msr(kMSR_AMD_CPPC_REQ, &req)) self->cppcReq_perCpu[0] = req;
                if (self->read_msr(kMSR_AMD_CPPC_STATUS, &st)) self->cppcStatusRaw = st;
            }
        } else {
            self->cppcCap1_perCpu[cn] = 0;
            pmRyzen_cppc_highest[cn] = 0;
            __sync_fetch_and_add(&c->invalidCores, 1);
        }
    }, &ctx);

    cppcCapValid = (ctx.validCores > 0 && ctx.invalidCores == 0 && isValidCPPCCap1(cppcCap1_perCpu[0]));
    if (cppcCapValid) {
        uint64_t cap0 = cppcCap1_perCpu[0];
        cppcBootLowest = (uint8_t)(cap0 & 0xFF);
        cppcBootLowestNonlinear = (uint8_t)((cap0 >> 8) & 0xFF);
        cppcBootNominal = (uint8_t)((cap0 >> 16) & 0xFF);
        cppcBootHighest = (uint8_t)((cap0 >> 24) & 0xFF);
    }
    IOLog("AMDCPUSupport::probeCPPC valid=%d (ok=%u bad=%u cap0=0x%08llX en=0x%llX req=0x%08llX)\n",
          cppcCapValid ? 1 : 0, ctx.validCores, ctx.invalidCores,
          cppcCap1_perCpu[0], cppcEnableRaw, cppcReq_perCpu[0]);
    return cppcCapValid;
}

bool AMDRyzenCPUPowerManagement::applyCPPCOnCurrentCore(bool writeEnable){
    int cn = cpu_number();
    if (cn < 0 || cn >= XNU_MAX_CPU) return false;

    uint64_t cap1 = cppcCap1_perCpu[cn];
    if (!isValidCPPCCap1(cap1)) {
        if (!read_msr(kMSR_AMD_CPPC_CAP1, &cap1) || !isValidCPPCCap1(cap1))
            return false;
        cppcCap1_perCpu[cn] = cap1;
        pmRyzen_cppc_highest[cn] = (uint8_t)((cap1 >> 24) & 0xFF);
    }

    if (writeEnable) {
        uint64_t en = 0;
        if (!read_msr(kMSR_AMD_CPPC_ENABLE, &en))
            return false;
        if ((en & 1ULL) == 0 || needsWakeRestore) {
            if (!write_msr(kMSR_AMD_CPPC_ENABLE, en | 1ULL))
                return false;
            en |= 1ULL;
        }
        if (cn == 0) cppcEnableRaw = en;
    }

    uint8_t lowest = (uint8_t)(cap1 & 0xFF);
    uint8_t highest = (uint8_t)((cap1 >> 24) & 0xFF);

    uint8_t maxP = (cppcMaxPerf == 0 || cppcMaxPerf > highest) ? highest : cppcMaxPerf;
    if (maxP < lowest) maxP = lowest;

    uint8_t minP = (cppcMinPerf == 0) ? lowest : cppcMinPerf;
    if (minP < lowest) minP = lowest;
    if (minP > maxP) minP = maxP;

    uint8_t desP = cppcDesPerf;
    if (desP != 0) {
        if (desP < minP) desP = minP;
        if (desP > maxP) desP = maxP;
    }

    uint64_t req = ((uint64_t)maxP) |
                   ((uint64_t)minP << 8) |
                   ((uint64_t)desP << 16) |
                   ((uint64_t)cppcEpp << 24);

    if (!write_msr(kMSR_AMD_CPPC_REQ, req))
        return false;

    cppcReq_perCpu[cn] = req;
    if (cn == 0) {
        uint64_t st = 0;
        if (read_msr(kMSR_AMD_CPPC_STATUS, &st)) cppcStatusRaw = st;
    }
    return true;
}

bool AMDRyzenCPUPowerManagement::enableAndApplyCPPC(){
    if (!cppcSupported || !cppcCapValid) return false;

    struct ApplyCtx {
        AMDRyzenCPUPowerManagement *self;
        volatile uint32_t failed;
    } ctx = { this, 0 };

    mp_rendezvous_no_intrs([](void *arg) {
        auto *c = static_cast<ApplyCtx*>(arg);
        if (!c->self->applyCPPCOnCurrentCore(true))
            __sync_fetch_and_add(&c->failed, 1);
    }, &ctx);

    return ctx.failed == 0;
}

bool AMDRyzenCPUPowerManagement::applyCPPCRequest(){
    if (!cppcActive) return false;

    struct ApplyCtx {
        AMDRyzenCPUPowerManagement *self;
        volatile uint32_t failed;
    } ctx = { this, 0 };

    mp_rendezvous_no_intrs([](void *arg) {
        auto *c = static_cast<ApplyCtx*>(arg);
        if (!c->self->applyCPPCOnCurrentCore(false))
            __sync_fetch_and_add(&c->failed, 1);
    }, &ctx);

    publishCPPCProperties();
    return ctx.failed == 0;
}

bool AMDRyzenCPUPowerManagement::setCPPCParams(uint8_t epp, uint8_t maxPerf, uint8_t minPerf, uint8_t desPerf){
    if (!cppcActive) return false;
    cppcEpp = epp;
    cppcMaxPerf = maxPerf;
    cppcMinPerf = minPerf;
    cppcDesPerf = desPerf;
    cppcLpmEnabled = (epp >= 0xC0 && maxPerf > 0 && maxPerf <= cppcBootNominal);
    return applyCPPCRequest();
}

void AMDRyzenCPUPowerManagement::setCPPCLpm(bool enabled){
    if (!cppcActive) return;
    cppcLpmEnabled = enabled;
    if (enabled) {
        cppcEpp = 0xC0;
        cppcMaxPerf = cppcBootNominal;
        cppcMinPerf = 0;
        cppcDesPerf = 0;
    } else {
        cppcEpp = cppcDefaultEpp;
        cppcMaxPerf = 0;
        cppcMinPerf = 0;
        cppcDesPerf = 0;
    }
    applyCPPCRequest();
}

void AMDRyzenCPUPowerManagement::publishCPPCProperties(){
    setProperty("CPPCSupported", cppcSupported);
    setProperty("CPPCCapValid", cppcCapValid);
    setProperty("CPPCActive", cppcActive);
    setProperty("CPPCHighestPerf", (uint64_t)cppcBootHighest, 32);
    setProperty("CPPCNominalPerf", (uint64_t)cppcBootNominal, 32);
    setProperty("CPPCLowestNonlinearPerf", (uint64_t)cppcBootLowestNonlinear, 32);
    setProperty("CPPCLowestPerf", (uint64_t)cppcBootLowest, 32);
    setProperty("CPPCEPP", (uint64_t)cppcEpp, 32);
    setProperty("CPPCMaxPerf", (uint64_t)cppcMaxPerf, 32);
    setProperty("CPPCMinPerf", (uint64_t)cppcMinPerf, 32);
    setProperty("CPPCDesPerf", (uint64_t)cppcDesPerf, 32);
    setProperty("CPPCCap1Raw", cppcCap1_perCpu[0], 64);
    setProperty("CPPCEnableRaw", cppcEnableRaw, 64);
    setProperty("CPPCReqRaw", cppcReq_perCpu[0], 64);
    setProperty("CPPCWakeRestoreCount", (uint64_t)cppcWakeRestoreCount, 32);
}

uint32_t AMDRyzenCPUPowerManagement::smnRead32(uint32_t addr){
    IOPCIAddressSpace space;
    space.bits = 0x00;
    fIOPCIDevice->configWrite32(space, (UInt8)kFAMILY_17H_PCI_CONTROL_REGISTER, addr);
    return fIOPCIDevice->configRead32(space, kFAMILY_17H_PCI_CONTROL_REGISTER + 4);
}

void AMDRyzenCPUPowerManagement::smnWrite32(uint32_t addr, uint32_t val){
    IOPCIAddressSpace space;
    space.bits = 0x00;
    fIOPCIDevice->configWrite32(space, (UInt8)kFAMILY_17H_PCI_CONTROL_REGISTER, addr);
    fIOPCIDevice->configWrite32(space, kFAMILY_17H_PCI_CONTROL_REGISTER + 4, val);
}

bool AMDRyzenCPUPowerManagement::sendSmuMp1Msg(uint32_t msg, uint32_t arg, uint32_t *outArg, uint32_t *outRsp){
    if (!fIOPCIDevice) return false;
    if (smuLock) IOLockLock(smuLock);

    // Wait for any in-flight SMU command to finish (bounded poll)
    uint32_t rsp = 0;
    for (int i = 0; i < 4000; i++) {
        rsp = smnRead32(kSMU_MP1_C2PMSG_RSP);
        if (rsp != 0) break;
        IODelay(10);
    }
    if (rsp == 0) {
        if (smuLock) IOLockUnlock(smuLock);
        if (outRsp) *outRsp = 0;
        return false;
    }

    // Clear response, write argument, write message
    smnWrite32(kSMU_MP1_C2PMSG_RSP, 0);
    smnWrite32(kSMU_MP1_C2PMSG_ARG, arg);
    smnWrite32(kSMU_MP1_C2PMSG_CMD, msg);

    rsp = 0;
    for (int i = 0; i < 8000; i++) {
        rsp = smnRead32(kSMU_MP1_C2PMSG_RSP);
        if (rsp != 0) break;
        IODelay(10);
    }

    uint32_t retArg = (outArg && rsp == kSMU_RSP_OK) ? smnRead32(kSMU_MP1_C2PMSG_ARG) : 0;
    if (smuLock) IOLockUnlock(smuLock);

    if (outArg) *outArg = retArg;
    if (outRsp) *outRsp = rsp;
    return rsp == kSMU_RSP_OK;
}

bool AMDRyzenCPUPowerManagement::probeGFXClk(){
    bool supportedFamilyModel =
        (cpuFamily == 0x17 && (cpuModel == 0x60 || cpuModel == 0x68)) || // Renoir / Lucienne
        (cpuFamily == 0x19 && cpuModel == 0x50);                         // Cezanne / Barcelo
    if (!supportedFamilyModel || !fIOPCIDevice) {
        gfxClkSupported = false;
        return false;
    }

    uint32_t ver = 0;
    uint32_t rsp = 0;
    bool ok = sendSmuMp1Msg(kSMU_MSG_GetSmuVersion, 0, &ver, &rsp);
    gfxClkSmuVersion = ver;
    gfxClkLastResult = rsp;
    gfxClkSupported = ok && ver != 0;
    IOLog("AMDCPUSupport::probeGFXClk supported=%d smuVer=0x%08X rsp=0x%X\n",
          gfxClkSupported ? 1 : 0, ver, rsp);
    return gfxClkSupported;
}

bool AMDRyzenCPUPowerManagement::readCurrentGfxClk(uint32_t *outMHz){
    if (!gfxClkSupported || !outMHz) return false;
    uint32_t mhz = 0;
    uint32_t rsp = 0;
    bool ok = sendSmuMp1Msg(kSMU_MSG_GetGfxclkFrequency, 0, &mhz, &rsp);
    gfxClkLastResult = rsp;
    if (ok && mhz > 0 && mhz <= 4000) {
        *outMHz = mhz;
        return true;
    }
    return false;
}

bool AMDRyzenCPUPowerManagement::applyGfxClkFloor(uint32_t mhz){
    if (!gfxClkSupported) return false;
    if (mhz == 0) mhz = kGFXCLK_MIN_FLOOR_MHZ;
    if (mhz < kGFXCLK_MIN_FLOOR_MHZ) mhz = kGFXCLK_MIN_FLOOR_MHZ;
    if (mhz > kGFXCLK_MAX_FLOOR_MHZ) mhz = kGFXCLK_MAX_FLOOR_MHZ;

    uint32_t rsp = 0;
    bool ok = sendSmuMp1Msg(kSMU_MSG_SetHardMinGfxClk, mhz, nullptr, &rsp);
    gfxClkLastResult = rsp;
    if (ok) {
        gfxClkMinMHz = mhz;
    }
    return ok;
}

bool AMDRyzenCPUPowerManagement::applyGfxClkCeiling(uint32_t mhz){
    if (!gfxClkSupported) return false;
    if (mhz == 0 || mhz > kGFXCLK_MAX_FLOOR_MHZ) mhz = kGFXCLK_MAX_FLOOR_MHZ;
    if (mhz < kGFXCLK_MIN_FLOOR_MHZ) mhz = kGFXCLK_MIN_FLOOR_MHZ;

    uint32_t rsp = 0;
    bool ok = sendSmuMp1Msg(kSMU_MSG_SetSoftMaxGfxClk, mhz, nullptr, &rsp);
    gfxClkLastResult = rsp;
    if (ok) {
        gfxClkAutoMaxMHz = mhz;
    }
    return ok;
}

bool AMDRyzenCPUPowerManagement::setMinGfxClk(uint32_t mhz){
    if (!gfxClkSupported) return false;
    if (mhz == 0) mhz = kGFXCLK_MIN_FLOOR_MHZ;
    if (mhz < kGFXCLK_MIN_FLOOR_MHZ) mhz = kGFXCLK_MIN_FLOOR_MHZ;
    if (mhz > kGFXCLK_MAX_FLOOR_MHZ) mhz = kGFXCLK_MAX_FLOOR_MHZ;

    gfxClkBaseMinMHz = mhz;
    gfxClkHighTicks = 0;
    gfxClkLowTicks = 0;
    bool ok = applyGfxClkFloor(mhz);
    publishGFXClkProperties();
    IOLog("AMDCPUSupport::setMinGfxClk base=%u ok=%d rsp=0x%X\n", mhz, ok ? 1 : 0, gfxClkLastResult);
    return ok;
}

bool AMDRyzenCPUPowerManagement::setGfxWorkloadMask(uint32_t mask){
    if (!gfxClkSupported) return false;
    uint32_t masked = mask & 0x3DU;
    uint32_t rsp = 0;
    bool ok = sendSmuMp1Msg(kSMU_MSG_SetWorkloadMask, masked, nullptr, &rsp);
    gfxClkLastResult = rsp;
    if (ok) {
        gfxClkWorkloadMask = masked;
    }
    publishGFXClkProperties();
    IOLog("AMDCPUSupport::setGfxWorkloadMask mask=0x%X ok=%d rsp=0x%X\n", masked, ok ? 1 : 0, rsp);
    return ok;
}

bool AMDRyzenCPUPowerManagement::setGfxAutoConfig(bool enabled, uint32_t maxMHz){
    if (!gfxClkSupported) return false;
    gfxClkAutoEnabled = enabled;
    if (maxMHz != 0) {
        uint32_t clamped = max(kGFXCLK_MIN_FLOOR_MHZ, min(kGFXCLK_MAX_FLOOR_MHZ, maxMHz));
        if (clamped < gfxClkBaseMinMHz) {
            gfxClkBaseMinMHz = clamped;
        }
        if (gfxClkMinMHz > clamped) {
            applyGfxClkFloor(clamped);
        }
        applyGfxClkCeiling(clamped);
    }
    gfxClkHighTicks = 0;
    gfxClkLowTicks = 0;
    gfxClkReadDivider = 0;
    if (!enabled) {
        if (timerEvent_gfx) {
            timerEvent_gfx->cancelTimeout();
        }
        if (gfxClkMinMHz != gfxClkBaseMinMHz) {
            applyGfxClkFloor(gfxClkBaseMinMHz);
        }
    } else if (!wentToSleep) {
        if (!timerEvent_gfx) {
            startGFXClkTimer();
        } else {
            timerEvent_gfx->setTimeoutMS(kGFXCLK_AUTO_POLL_MS);
        }
    }
    publishGFXClkProperties();
    IOLog("AMDCPUSupport::setGfxAutoConfig enabled=%d max=%u base=%u\n",
          gfxClkAutoEnabled ? 1 : 0, gfxClkAutoMaxMHz, gfxClkBaseMinMHz);
    return true;
}

static bool parseSerializedIntKey(const char *xml, const char *keyTag, uint32_t *outVal) {
    if (!xml || !keyTag || !outVal) return false;
    const char *p = strstr(xml, keyTag);
    if (!p) return false;
    p += strlen(keyTag);
    const char *intTag = strstr(p, "<integer");
    if (!intTag || (intTag - p) > 64) return false;
    const char *gt = strchr(intTag, '>');
    if (!gt) return false;
    p = gt + 1;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

    uint64_t val = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')))
            return false;
        while (true) {
            char c = *p++;
            if (c >= '0' && c <= '9') val = (val << 4) | (uint64_t)(c - '0');
            else if (c >= 'a' && c <= 'f') val = (val << 4) | (uint64_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') val = (val << 4) | (uint64_t)(c - 'A' + 10);
            else break;
        }
    } else if (*p >= '0' && *p <= '9') {
        while (*p >= '0' && *p <= '9') {
            val = val * 10ULL + (uint64_t)(*p++ - '0');
        }
    } else {
        return false;
    }

    *outVal = (uint32_t)val;
    return true;
}

bool AMDRyzenCPUPowerManagement::readGpuActivityPct(uint32_t *outPct){
    if (!outPct) return false;

    if (gpuAccel && gpuAccel->isInactive()) {
        gpuAccel->release();
        gpuAccel = nullptr;
    }

    if (!gpuAccel) {
        if (gfxClkProbeCooldown > 0) {
            gfxClkProbeCooldown--;
            return false;
        }
        gfxClkProbeCooldown = 4; // retry every ~2s until IOAccelerator attaches
        OSDictionary *match = IOService::serviceMatching("IOAccelerator");
        if (match) {
            OSIterator *iter = IOService::getMatchingServices(match);
            match->release();
            if (iter) {
                IOService *svc = OSDynamicCast(IOService, iter->getNextObject());
                if (svc) {
                    svc->retain();
                    gpuAccel = svc;
                }
                iter->release();
            }
        }
        if (!gpuAccel) return false;
    }

    // IOAccelerator generates PerformanceStatistics dynamically inside serializeProperties()
    OSSerialize *s = OSSerialize::withCapacity(32768);
    if (!s) return false;

    bool found = false;
    if (gpuAccel->serializeProperties(s)) {
        const char *xml = s->text();
        uint32_t v = 0;
        if (parseSerializedIntKey(xml, "<key>GPU Activity(%)</key>", &v) ||
            parseSerializedIntKey(xml, "<key>Device Utilization %</key>", &v)) {
            *outPct = (v > 100U) ? 100U : v;
            found = true;
        }
    }
    s->release();
    return found;
}

void AMDRyzenCPUPowerManagement::updateGFXClkAuto(){
    if (!serviceInitialized || wentToSleep || wakeCpbStage != 0 || !gfxClkSupported || !gfxClkAutoEnabled) {
        return;
    }

    uint32_t prevCur = gfxClkCurrentMHz;
    uint32_t prevBusy = gfxClkBusyPct;
    uint32_t prevMin = gfxClkMinMHz;

    uint32_t busy = 0;
    bool haveBusy = readGpuActivityPct(&busy);
    if (haveBusy) {
        gfxClkBusyPct = busy;
    }

    bool floorChanged = false;
    if (haveBusy) {
        // Explicit ceiling set via SetSoftMaxGfxClk (defaults to 2000 MHz Performance when unlinked)
        uint32_t cap = gfxClkAutoMaxMHz;
        if (cap < gfxClkBaseMinMHz) {
            cap = gfxClkBaseMinMHz;
        }

        if (busy >= 80U) {
            if (gfxClkHighTicks < 255) gfxClkHighTicks++;
        } else {
            gfxClkHighTicks = 0;
        }

        uint32_t desired = gfxClkBaseMinMHz;
        if (busy >= 80U && gfxClkHighTicks >= 1) {
            desired = cap;
        } else if (busy >= 55U) {
            desired = min(cap, 1400U);
        } else if (busy >= 25U) {
            desired = min(cap, 1000U);
        }
        if (desired < gfxClkBaseMinMHz) {
            desired = gfxClkBaseMinMHz;
        }

        if (gfxClkMinMHz > cap) {
            // Immediately honor a tighter mode ceiling
            gfxClkLowTicks = 0;
            floorChanged = applyGfxClkFloor(cap);
        } else if (desired > gfxClkMinMHz) {
            // Fast attack on rising GPU load
            gfxClkLowTicks = 0;
            floorChanged = applyGfxClkFloor(desired);
        } else if (gfxClkMinMHz > gfxClkBaseMinMHz) {
            // Per-tier hysteresis step-down (4 ticks = 2.0s below tier threshold)
            uint32_t dropThresh = 20U;
            uint32_t nextFloor = gfxClkBaseMinMHz;
            if (gfxClkMinMHz > 1400U) {
                dropThresh = 65U;
                nextFloor = max(gfxClkBaseMinMHz, min(cap, 1400U));
            } else if (gfxClkMinMHz > 1000U) {
                dropThresh = 42U;
                nextFloor = max(gfxClkBaseMinMHz, min(cap, 1000U));
            }

            if (busy < dropThresh) {
                if (++gfxClkLowTicks >= 4) {
                    gfxClkLowTicks = 0;
                    if (nextFloor != gfxClkMinMHz) {
                        floorChanged = applyGfxClkFloor(nextFloor);
                    }
                }
            } else {
                gfxClkLowTicks = 0;
            }
        } else {
            gfxClkLowTicks = 0;
        }
    }

    if (floorChanged || ++gfxClkReadDivider >= kGFXCLK_SMU_READ_DIVIDER) {
        gfxClkReadDivider = 0;
        readCurrentGfxClk(&gfxClkCurrentMHz);
    }

    if (++gfxClkPubDivider >= 2 || prevMin != gfxClkMinMHz || prevCur != gfxClkCurrentMHz || prevBusy != gfxClkBusyPct) {
        gfxClkPubDivider = 0;
        publishGFXClkProperties();
    }
}

void AMDRyzenCPUPowerManagement::startGFXClkTimer(){
    if (!workLoop || !gfxClkSupported || timerEvent_gfx) return;

    timerEvent_gfx = IOTimerEventSource::timerEventSource(this, [](OSObject *object, IOTimerEventSource *sender) {
        AMDRyzenCPUPowerManagement *provider = OSDynamicCast(AMDRyzenCPUPowerManagement, object);
        if (!provider) return;
        provider->updateGFXClkAuto();
        if (!provider->wentToSleep && provider->gfxClkAutoEnabled) {
            sender->setTimeoutMS(kGFXCLK_AUTO_POLL_MS);
        }
    });
    if (timerEvent_gfx) {
        workLoop->addEventSource(timerEvent_gfx);
        timerEvent_gfx->setTimeoutMS(1000); // initial settle delay
    }
}

void AMDRyzenCPUPowerManagement::publishGFXClkProperties(){
    setProperty("GFXClkSupported", gfxClkSupported);
    setProperty("GFXClkMinMHz", (uint64_t)gfxClkMinMHz, 32);
    setProperty("GFXClkBaseMinMHz", (uint64_t)gfxClkBaseMinMHz, 32);
    setProperty("GFXClkCurrentMHz", (uint64_t)gfxClkCurrentMHz, 32);
    setProperty("GFXClkBusyPct", (uint64_t)gfxClkBusyPct, 32);
    setProperty("GFXClkAutoEnabled", gfxClkAutoEnabled);
    setProperty("GFXClkAutoMaxMHz", (uint64_t)gfxClkAutoMaxMHz, 32);
    setProperty("GFXClkWorkloadMask", (uint64_t)gfxClkWorkloadMask, 32);
    setProperty("GFXClkSmuVersion", (uint64_t)gfxClkSmuVersion, 32);
    setProperty("GFXClkLastResult", (uint64_t)gfxClkLastResult, 32);
}

uint32_t AMDRyzenCPUPowerManagement::getHPcpus(){
    return pmRyzen_hpcpus;
}

EXPORT extern "C" kern_return_t amdryzencpupm_kern_start(kmod_info_t *, void *) {
    // Report success but actually do not start and let I/O Kit unload us.
    // This works better and increases boot speed in some cases.
    PE_parse_boot_argn("liludelay", &ADDPR(debugPrintDelay), sizeof(ADDPR(debugPrintDelay)));
    ADDPR(debugEnabled) = checkKernelArgument("-amdpdbg");
    
//    IOLog("AMDCPUSupport::enter dlinking..\n");
//
//    pmRyzen_symtable_ready = 0;
//
//    pmRyzen_symtable._wrmsr_carefully = lookup_symbol("_wrmsr_carefully");
//    pmRyzen_symtable._KUNCUserNotificationDisplayAlert = lookup_symbol("_KUNCUserNotificationDisplayAlert");
//    pmRyzen_symtable._cpu_to_processor = lookup_symbol("_cpu_to_processor");
//    pmRyzen_symtable._tscFreq = lookup_symbol("_tscFreq");
//    pmRyzen_symtable._pmDispatch = lookup_symbol("_pmDispatch");
//    pmRyzen_symtable._pmUnRegister = lookup_symbol("_pmUnRegister");
//    pmRyzen_symtable._cpu_NMI_interrupt = lookup_symbol("_cpu_NMI_interrupt");
//    pmRyzen_symtable._NMIPI_enable = lookup_symbol("_NMIPI_enable");
//    pmRyzen_symtable._i386_cpu_IPI = lookup_symbol("_i386_cpu_IPI");
//    pmRyzen_symtable_ready = 1;
//    IOLog("AMDCPUSupport::enter link finished.\n");
    
    return KERN_SUCCESS;
}

EXPORT extern "C" kern_return_t amdryzencpupm_kern_stop(kmod_info_t *, void *) {
    // It is not safe to unload VirtualSMC plugins!
    return KERN_FAILURE;
}



