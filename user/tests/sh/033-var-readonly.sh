readonly R=1; R=2 2>/dev/null; echo $R; (R=3) 2>/dev/null || echo failed
