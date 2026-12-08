;;; libresearch-read-test.el --- ERT for the reader snippet of docs/reader.org -*- lexical-binding: t; -*-

;; Run by tests/test-emacs.c against the block extracted from
;; docs/reader.org, with LRS_FAKE_LIBRESEARCH and LRS_FAKE_LIBRESEARCH_FAIL
;; naming fake programs.

(require 'ert)
(require 'libresearch-read)

(ert-deftest libresearch-read-to-inbox-writes-org ()
  (let* ((libresearch-read-program (getenv "LRS_FAKE_LIBRESEARCH"))
         (libresearch-read-inbox (make-temp-file "lrs-inbox" t))
         (file (libresearch-read-to-inbox "https://en.wikipedia.org/wiki/Tallow")))
    (should (file-exists-p file))
    (should (string-match-p "_tallow_page\\.org\\'" file))
    (with-temp-buffer
      (insert-file-contents file)
      (should (string-prefix-p "#+title: Tallow page\n" (buffer-string)))
      (should (string-match-p "#\\+source: https://en.wikipedia.org/wiki/Tallow" (buffer-string))))))

(ert-deftest libresearch-read-org-buffer ()
  (let ((libresearch-read-program (getenv "LRS_FAKE_LIBRESEARCH")))
    (libresearch-read-org "https://example.org/x")
    (with-current-buffer "*libresearch read*"
      (should (string-prefix-p "#+title: Tallow page" (buffer-string))))))

(ert-deftest libresearch-read-server-argument ()
  (let ((libresearch-read-program (getenv "LRS_FAKE_LIBRESEARCH"))
        (libresearch-read-server "http://127.0.0.1:8087"))
    (should (string-match-p "#\\+server: http://127.0.0.1:8087"
                            (libresearch-read--org "https://example.org/x")))))

(ert-deftest libresearch-read-failure-signals ()
  (let ((libresearch-read-program (getenv "LRS_FAKE_LIBRESEARCH_FAIL")))
    (should-error (libresearch-read--org "https://example.org/x"))))

;;; libresearch-read-test.el ends here
