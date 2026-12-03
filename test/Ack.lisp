((label ack
   (lambda (m n)
     (if (eq m 0)
         (+ n 1)
         (if (eq n 0)
             (ack (- m 1) 1)
             (ack (- m 1) (ack m (- n 1)))))))
 3 10)
