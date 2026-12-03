#!/bin/bash
# Frontend-owned follow-up for the GoW Graphics Probe menu entry.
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
cd "/$directory/ports/gow-gpu-probe" || { pm_finish; exit 1; }
{
    printf 'framebuffer_probe_started=%s\n' "$(date -Iseconds)"
    if ps -eo stat=,args= | grep -Eq '^D[^[:space:]]*[[:space:]]+/tmp/gow-offscreen\.[^/]+/probe([[:space:]]|$)'; then
        printf 'framebuffer_probe=blocked_by_previous_diagnostics\n'
    else
        $ESUDO chmod +x ./gles-framebuffer-probe
        pm_platform_helper "$PWD/gles-framebuffer-probe"
        export MESA_SHADER_CACHE_DISABLE=true
        timeout -k 2 8 ./gles-framebuffer-probe
        printf 'framebuffer_exit=%s\n' "$?"
    fi
    printf 'framebuffer_probe_complete=yes\n'
} >framebuffer.log 2>&1
pm_finish
