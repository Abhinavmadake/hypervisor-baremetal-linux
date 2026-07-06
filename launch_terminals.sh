#!/bin/bash

# Ensure everything is built
make

# Launch the persistent Hypervisor Daemon in a new terminal window
osascript -e 'tell app "Terminal" to do script "cd /Users/abhinavmadake/hv_project && ./hv_daemon"'

# Wait a brief moment for the daemon to start up and open its UNIX socket
sleep 2

# Launch the new Virtual UART MMIO client
osascript -e 'tell app "Terminal" to do script "cd /Users/abhinavmadake/hv_project && ./hv_client client_mmio.bin"'

# Launch the Addition client just to prove the dashboard can monitor multiple distinct behaviors
osascript -e 'tell app "Terminal" to do script "cd /Users/abhinavmadake/hv_project && ./hv_client client_add.bin 200 400"'

echo "Hypervisor Daemon is running."
echo "Watch the beautiful Typewriter effect in the MMIO Terminal as characters stream directly from guest memory!"
