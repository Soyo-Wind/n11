((label bench
   (lambda (build loop_gc)
     (loop_gc 5000 (build 10000 nil))))
 (label build
   (lambda (n lst)
     (if (eq n 0)
         lst
         (build (- n 1) (cons n lst)))))
 (label loop_gc
   (lambda (n big_list)
     (if (eq n 0)
         (car big_list)
         (loop_gc (- n 1) big_list)))))
