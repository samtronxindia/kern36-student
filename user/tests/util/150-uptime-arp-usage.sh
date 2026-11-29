uptime -x > /dev/null 2>&1; echo "status $?"; uptime foo > /dev/null 2>&1; echo "status $?"; uptime -p | cut -c1-3
arp -z > /dev/null 2>&1; echo "status $?"; arp foo > /dev/null 2>&1; echo "status $?"
