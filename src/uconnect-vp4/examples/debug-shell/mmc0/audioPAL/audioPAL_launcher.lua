-- SPDX-License-Identifier: GPL-2.0-or-later
-- Root shell on the serial console, through a developer hook of the stock boot.sh: with
-- /fs/mmc0/debugAudioPAL present it links /usr/bin/cmc/service/platform/audioPAL to
-- /fs/mmc0/audioPAL and runs this file. Take the link away, start the shell in place of login,
-- then go on with the original.
local dir = "/usr/bin/cmc/service/platform/audioPAL"
os.remove(dir)
os.execute("(sleep 2; slay -f login; HOME=/ PS1='cmc# ' /bin/sh -i </dev/ser3 >/dev/ser3 2>&1) &")
dofile(dir .. "/audioPAL_launcher.lua")
