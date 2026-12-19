#!/system/bin/sh
# Mark setup complete on fresh userdata wipes (bring-up workaround while GmsCore Chimera is broken)

if [ "$(settings get global device_provisioned 2>/dev/null)" != "1" ]; then
    settings put global device_provisioned 1
fi
if [ "$(settings get secure user_setup_complete 2>/dev/null)" != "1" ]; then
    settings put secure user_setup_complete 1
fi
if [ "$(settings get global setup_skipped 2>/dev/null)" != "1" ]; then
    settings put global setup_skipped 1
fi
