#!/vendor/bin/sh
#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

# Give wlan0 the address the modem keeps for this phone, and publish it for the
# Wi-Fi vendor service. init runs this once the modem answers. Without one, the
# driver's own random address stays.

# The modem gives the address with its last byte first
address=$(/vendor/bin/qmicli -d qrtr://0 --dms-get-mac-address=wlan 2>/dev/null |
    /vendor/bin/grep -oE '([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}' |
    /vendor/bin/sed -n '1s/\(..\):\(..\):\(..\):\(..\):\(..\):\(..\)/\6:\5:\4:\3:\2:\1/p')

case "$address" in
    "" | 00:00:00:00:00:00) exit 0 ;;
esac

# wlanaddr waits for wlan0
/vendor/bin/setprop vendor.wifi.factory_address "$address"
exec /vendor/bin/wlanaddr wlan0 "$address"
