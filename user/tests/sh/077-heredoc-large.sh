{ i=0; while [ $i -lt 300 ]; do echo "line $i of the large heredoc ..........."; i=$((i+1)); done; } > gen.sh.part
n=$(cat <<EOF | wc -l
$(cat gen.sh.part)
EOF
); echo $n
