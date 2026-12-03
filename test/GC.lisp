((label loop
   (lambda (n acc)
     (if (eq n 0)
         acc
         (loop (- n 1) (+ acc 1)))))
 1000000 0)
