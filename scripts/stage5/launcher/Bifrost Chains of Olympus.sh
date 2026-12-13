#!/bin/bash
# Local Bifrost test: Chains of Olympus with the GLES renderer (recorded menu input, two runs).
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
if [ -n "${sdl_controllerconfig:-}" ]; then
    export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
fi
pm_platform_helper "/home/ark/.local/share/project-bifrost/coo-first-boot.bdG6Ku/live-gles.7nhfzf/native"
"/home/ark/.local/share/project-bifrost/coo-first-boot.bdG6Ku/live-gles.7nhfzf/run.sh" >"/home/ark/.local/share/project-bifrost/coo-first-boot.bdG6Ku/live-gles.7nhfzf/live-gles.log" 2>&1
pm_finish
