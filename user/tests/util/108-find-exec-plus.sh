mkdir a; touch a/1 a/2; find a -type f -exec echo files: {} + | wc -w
