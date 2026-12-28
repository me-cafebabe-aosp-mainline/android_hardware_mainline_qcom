# Wi-Fi address from the modem

Some Qualcomm phones keep their Wi-Fi address in the modem's storage only. The
mainline driver then makes up a random one at each boot.

`set_wlan_address` asks the modem for it, gives it to `wlan0` and publishes it
as `vendor.wifi.factory_address` for the Wi-Fi HAL in
`hardware/mainline/common/interfaces/wifi/mainline`.

## Use

- Install `set_wlan_address`, `wlanaddr` (in `hardware/mainline/common`) and
  `qmicli`.
- Start the service `set_wlan_address` from the device's init rc, once the modem
  answers.
- Label `/vendor/bin/set_wlan_address.sh` and allow it to use QRTR, to set an
  interface's address and to set the property.

`test_set_wlan_address.sh` checks the script on a computer, without a phone.

Tested on a realme 5i (SM6125, WCN3990).
