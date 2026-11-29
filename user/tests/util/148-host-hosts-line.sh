printf '127.0.0.1 localhost kern36 # two names\n10.0.0.1 other\n' > hosts
K36_HOSTS=$PWD/hosts host localhost; K36_HOSTS=$PWD/hosts host kern36; K36_HOSTS=$PWD/hosts host other
