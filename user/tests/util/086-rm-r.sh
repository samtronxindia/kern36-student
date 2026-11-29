mkdir -p d/e; touch d/f d/e/g; rm -r d; ls; mkdir x; rm x 2>/dev/null; echo $?
