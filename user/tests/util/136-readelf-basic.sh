cp "$(command -v cat)" prog; readelf -h prog | grep -E 'Magic|Class|Data|Type|Machine|Size of this'
readelf -l prog | grep -c '^  LOAD'; readelf -l prog | grep -E 'What kern36|stack is|refused'
readelf -s prog; readelf -S prog | grep -E '^  \[ 0\]|Key to'
