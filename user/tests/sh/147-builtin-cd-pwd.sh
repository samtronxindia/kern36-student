mkdir -p sub/dir; cd sub/dir; basename $(pwd); cd ..; basename "$PWD"; cd - >/dev/null; basename $(pwd)
