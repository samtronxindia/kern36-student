touch f; chmod 600 f; stat -c %a f; chmod u+x,g+r f; stat -c %a f; chmod a-w f; stat -c %a f; chmod 755 f; stat -c %A f
