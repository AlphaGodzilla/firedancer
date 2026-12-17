$(call add-objs,fd_arbfilter,fd_discof)
$(call add-objs,fd_shdecfilter,fd_discof)
$(call add-hdrs,fd_arbfilter.h fd_arbnotify.h fd_shdecfilter.h fd_txnfail.h)
ifdef FD_HAS_HOSTED
$(call make-unit-test,test_arbfilter,test_arbfilter,fd_discof fd_ballet fd_util)
$(call run-unit-test,test_arbfilter)
$(call make-unit-test,test_shdecfilter,test_shdecfilter,fd_discof fd_ballet fd_util)
$(call run-unit-test,test_shdecfilter)
endif
