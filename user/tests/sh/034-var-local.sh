x=global; f() { local x=inside; echo $x; }; f; echo $x
