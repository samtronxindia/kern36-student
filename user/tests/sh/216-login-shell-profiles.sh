mkdir h; printf 'echo PROFILE-HOME\n' > h/.profile; printf 'echo SCRIPT\n' > s.sh
HOME=$PWD/h sh -l s.sh | grep -E '^(PROFILE-HOME|SCRIPT)$'
HOME=$PWD/h sh s.sh
