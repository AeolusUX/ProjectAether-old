#!/bin/bash
# Project Aether: God of War: Chains of Olympus (native). The first launch builds the game from your ISO.
if [ -d /opt/system/Tools/PortMaster ]; then controlfolder=/opt/system/Tools/PortMaster
elif [ -d /opt/tools/PortMaster ]; then controlfolder=/opt/tools/PortMaster
elif [ -d "${XDG_DATA_HOME:-$HOME/.local/share}/PortMaster" ]; then controlfolder=${XDG_DATA_HOME:-$HOME/.local/share}/PortMaster
else controlfolder=/roms/ports/PortMaster; fi
source "$controlfolder/control.txt"
[ -f "$controlfolder/mod_${CFW_NAME}.txt" ] && source "$controlfolder/mod_${CFW_NAME}.txt"
get_controls
[ -n "${sdl_controllerconfig:-}" ] && export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
GAMEDIR=$(cd "$(dirname "$0")" && pwd)/aether-coo
pm_platform_helper "$GAMEDIR/build/aether-coo"
"$GAMEDIR/play.sh"
pm_finish
