mkdir a; printf x > a/f; printf yy > a/g; find a -type f -exec wc -c {} \; | sort
