printf 'cat\ndog\nbird\ncow\n' > f; grep -E 'c(a|o)[tw]' f; grep -E '^(dog|bird)$' f
