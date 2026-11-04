;;; libresearch-research-test.el --- ERT tests for the documented snippet -*- lexical-binding: t; -*-

;; Run by tests/test-emacs.c against the elisp block of docs/research.org,
;; with LRS_FAKE_LIBRESEARCH and LRS_FAKE_LIBRESEARCH_FAIL naming fake
;; programs (no libresearch, no network, no model).

;;; Code:

(require 'ert)
(require 'libresearch-research)

(defun libresearch-test--wait (process)
  "Wait until PROCESS has exited and its sentinel has run."
  (while (process-live-p process)
    (accept-process-output process 0.05))
  ;; let the sentinel run
  (accept-process-output nil 0.1))

(ert-deftest libresearch-test-slug ()
  (should (equal (libresearch--slug "What are GObject toggle refs?") "what_are_gobject_toggle_refs"))
  (should (equal (libresearch--slug "  !!  ") "research"))
  (should (<= (length (libresearch--slug (make-string 200 ?a))) 60)))

(ert-deftest libresearch-test-command ()
  (let ((libresearch-program "lr")
        (libresearch-server "http://127.0.0.1:8087")
        (libresearch-research-extra-args '("-P" "10")))
    (should (equal (libresearch--command "-q is a question" t)
                   '("lr" "--server" "http://127.0.0.1:8087" "research" "-f" "org" "--progress"
                     "--deep" "-P" "10" "--" "-q is a question")))))

(ert-deftest libresearch-test-research ()
  (let* ((libresearch-program (getenv "LRS_FAKE_LIBRESEARCH"))
         (process (libresearch-research "hello -world" nil))
         (buffer (process-buffer process)))
    (libresearch-test--wait process)
    (with-current-buffer buffer
      (should (derived-mode-p 'org-mode))
      (should (string-match-p "^#\\+title: hello -world$" (buffer-string)))
      (should (string-match-p "^\\* Sources$" (buffer-string)))
      (should-not (buffer-modified-p)))
    (kill-buffer buffer)))

(ert-deftest libresearch-test-failure ()
  (let* ((libresearch-program (getenv "LRS_FAKE_LIBRESEARCH_FAIL"))
         (process (libresearch-research "anything" t))
         (buffer (process-buffer process)))
    (libresearch-test--wait process)
    (with-current-buffer buffer
      (should (string-match-p "exited with 5" (buffer-string))))
    (kill-buffer buffer)))

(ert-deftest libresearch-test-save ()
  (let* ((libresearch-program (getenv "LRS_FAKE_LIBRESEARCH"))
         (libresearch-notes-inbox (make-temp-file "inbox" t))
         (process (libresearch-research "Save me, please" nil))
         (buffer (process-buffer process)))
    (libresearch-test--wait process)
    (with-current-buffer buffer
      (let ((file (libresearch-research-save)))
        (should (equal (file-name-nondirectory file) "save_me_please.org"))
        (should (file-exists-p file))))
    (kill-buffer buffer)
    (delete-directory libresearch-notes-inbox t)))

(ert-deftest libresearch-test-empty-question ()
  (should-error (libresearch-research "   ") :type 'user-error))

;;; libresearch-research-test.el ends here
