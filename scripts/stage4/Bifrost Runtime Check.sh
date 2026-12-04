#!/bin/bash
# Local Ports diagnostic. Its payload contains a synthetic program only.
if [ -d /opt/system/Tools/PortMaster ]; then
    controlfolder=/opt/system/Tools/PortMaster
elif [ -d /opt/tools/PortMaster ]; then
    controlfolder=/opt/tools/PortMaster
else
    controlfolder=/roms/ports/PortMaster
fi
source "$controlfolder/control.txt"
if [ -f "$controlfolder/mod_${CFW_NAME}.txt" ]; then
    source "$controlfolder/mod_${CFW_NAME}.txt"
fi
get_controls
cd "/$directory/ports/bifrost-runtime-check" || { pm_finish; exit 1; }
{
    printf 'frontend_runtime_check_started=%s\n' "$(date -Iseconds)"
    printf 'frontend_cfw=%s\n' "$CFW_NAME"
    pm_platform_helper "$PWD/run-headless-bundle.sh"
    timeout -k 3 90 sh ./run-headless-bundle.sh
    printf 'runtime_check_exit=%s\n' "$?"
    printf 'runtime_check_complete=yes\n'
} > runtime-check.log 2>&1
pm_finish
