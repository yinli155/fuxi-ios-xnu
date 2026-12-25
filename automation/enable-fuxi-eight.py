from pathlib import Path
root=Path('/mnt/e/ios2')
def edit(path, pairs):
    p=root/path
    s=p.read_text()
    for old,new in pairs:
        if s.count(old)!=1: raise SystemExit(f'Anchor not unique: {path}: {old[:90]!r}')
        s=s.replace(old,new)
    p.write_text(s)
edit('hakios-xnu-kernel/xnuloader/loader.c',[
('int fuxi_smp_probe = 0;', 'int fuxi_smp_probe = 0, fuxi_all_cores = 0;'),
('\t\tfuxi_smp_probe |= fuxi_build && starts_with(c, "cpus=2")', '\t\tfuxi_all_cores |= fuxi_build && starts_with(c, "cpus=8") && (c == pi.cmdline || c[-1] == \' \') &&\n\t\t    (c[6] == 0 || c[6] == \' \');\n\t\tfuxi_smp_probe |= fuxi_build && starts_with(c, "cpus=2")'),
('more_cores = fuxi_smp_probe;', 'fuxi_smp_probe |= fuxi_all_cores;\n\t\tmore_cores = fuxi_smp_probe;'),
('int64_t state = psci_call(PSCI_AFFINITY_INFO, FUXI_SECONDARY_MPIDR, 0, 0);\n\t\t\tprint("fuxi: secondary MPIDR 100 before XNU: PSCI affinity %x\\n", (uint64_t)state);\n\t\t\tif (state != PSCI_AFFINITY_OFF) {\n\t\t\t\tprint("fuxi: secondary core unavailable; XNU not started\\n");\n\t\t\t\treturn 0;\n\t\t\t}', '''for (unsigned i = 1; i < (fuxi_all_cores ? 8u : 2u); i++) {
                uint64_t mpidr = i * FUXI_SECONDARY_MPIDR;
                int64_t state = psci_call(PSCI_AFFINITY_INFO, mpidr, 0, 0);
                print("fuxi: secondary MPIDR %x before XNU: PSCI affinity %x\\n", mpidr, (uint64_t)state);
                if (state != PSCI_AFFINITY_OFF) {
                    print("fuxi: secondary core unavailable; XNU not started\\n");
                    return 0;
                }
            }'''),
('cpu_mpidr[cpu_count++] = FUXI_SECONDARY_MPIDR;\n\t\tprint("cores for the kernel, in the order it takes them: 0 100\\n");','''for (unsigned i = 1; i < (fuxi_all_cores ? 8u : 2u); i++) {
            cpu_mpidr[cpu_count++] = i * FUXI_SECONDARY_MPIDR;
        }
        print("cores for the kernel, in the order it takes them:%s\\n",
            fuxi_all_cores ? " 0 100 200 300 400 500 600 700" : " 0 100");'''),
('print("fuxi: secondary MPIDR 100 after XNU: PSCI affinity %x\\n", (uint64_t)state);','print("fuxi: secondary MPIDR %x after XNU: PSCI affinity %x\\n", cpu_mpidr[i], (uint64_t)state);'),
('"GenericARMPE: 2 of 2 processors are running\\n") ||','fuxi_all_cores ?\n\t\t        "GenericARMPE: 8 of 8 processors are running\\n" : "GenericARMPE: 2 of 2 processors are running\\n") ||'),
('"GenericARMPE: the slower cores started too: 2 processors running\\n")) &&','fuxi_all_cores ?\n\t\t        "GenericARMPE: the slower cores started too: 8 processors running\\n" :\n\t\t        "GenericARMPE: the slower cores started too: 2 processors running\\n")) &&')])
edit('hakios-xnu-kernel/devices/fuxi/pack.py',[
('kernel_args = ["cpus=2" if args.smp_probe else "cpus=1"]','kernel_args = ["cpus=8" if args.all_cores else "cpus=2" if args.smp_probe else "cpus=1"]'),
('    if args.smp_probe:\n        report["smp_probe"] = True','    if args.smp_probe:\n        report["smp_probe"] = True\n    if args.all_cores:\n        report["smp_cores"] = 8'),
('    parser.add_argument("--gpu-probe"','    parser.add_argument("--all-cores", action="store_true", help="start all eight Fuxi cores")\n    parser.add_argument("--gpu-probe"'),
('    if args.smp_probe and (not args.trust','    if args.all_cores and not (args.smp_probe and args.root_mode == "darwin"):\n        parser.error("--all-cores requires Darwin SMP")\n    if args.smp_probe and (not args.trust')])
edit('scratch/build-fuxi-embedded-loader.sh', [('cmdline="cpus=2 rd=md0 fuxi_gop=1"','case "${FUXI_SMP_CORES:-2}" in 2|8) ;; *) exit 2 ;; esac\n            cmdline="cpus=${FUXI_SMP_CORES:-2} rd=md0 fuxi_gop=1"')])
edit('scratch/pack-fuxi-embedded-image.sh', [('bootstrap+=(--smp-probe --gop-snapshot)','bootstrap+=(--smp-probe --gop-snapshot)\n            if [[ ${FUXI_SMP_CORES:-2} == 8 ]]; then bootstrap+=(--all-cores); fi')])
edit('scratch/fuxi-r09-probe.ps1', [('if ($smpProbe) { $issuedRecord.smp_probe = $true }','if ($smpProbe) { $issuedRecord.smp_probe = $true }\n    if ($manifest[\'smp_cores\']) { $issuedRecord.smp_cores = $manifest.smp_cores }')])
