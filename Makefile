# Everything git tracks, plus new files that are not ignored.
.PHONY: pack
pack:
	rm -f submission.zip
	git ls-files --cached --others --exclude-standard | zip -q submission.zip -@
