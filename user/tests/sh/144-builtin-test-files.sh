touch tf; mkdir td; [ -f tf ] && echo file; [ -d td ] && echo dir; [ -e nope ] || echo missing; [ -s tf ] || echo empty
