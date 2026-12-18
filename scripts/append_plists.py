import os, plistlib

p_hdr = os.path.expanduser('~/iosplayground/UniXNU/out/daisy/ios-16.7.16-20H392/daisy/tree/.cache/xnu-work/bsd/dev/daisy_var_image.h')
BUILD = '20H392'

plists = {
    'plist_migration': {
        'LastSystemVersion': BUILD,
        'DMUserDataDisposition': {'SyntheticDidUpgrade': False, 'buildVersion': BUILD},
    },
    'plist_springboard': {
        'BKNoWatchdogs': True,
        'FBLaunchWatchdogExceptions': {'com.apple.purplebuddy': 100.0},
        'MCForceShowCloudConfigurationUI': False,
    },
    'plist_purplebuddy': {
        'SetupDone': True,
        'SetupFinishedAllSteps': True,
        'SetupVersion': 11,
        'daemonizeNeedsToRun': False,
    },
    'plist_purplebuddy_nb': {
        k: False for k in (
            'ShouldRunDiagnosticsMiniBuddy', 'ShouldRunHSA2MiniBuddy', 'ShouldRunKeychainSyncMiniBuddy',
            'ShouldRunMesaMiniBuddy', 'ShouldRunPaymentMiniBuddy', 'ShouldRunStandardMiniBuddy',
            'SilentICDPUpgrade',
        )
    },
    'plist_mc_nb': {
        'LockdownActivationIndicatesCloudConfigurationAvailable': False,
    },
}

out = []
for name, obj in plists.items():
    data = plistlib.dumps(obj, fmt=plistlib.FMT_BINARY)
    out.append(f'static const unsigned int {name}_len = {len(data)}u;')
    out.append(f'static const unsigned char {name}[] = {{')
    for i in range(0, len(data), 16):
        chunk = data[i:i+16]
        out.append('    ' + ', '.join(f'0x{b:02x}' for b in chunk) + ',')
    out.append('};')

with open(p_hdr, 'a') as f:
    f.write('\n' + '\n'.join(out) + '\n')
print('Appended 5 skip-setup binary plists to daisy_var_image.h')
