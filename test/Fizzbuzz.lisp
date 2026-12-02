((lambda (rev)
   ((lambda (fizzbuzz)
      (rev (fizzbuzz 1 3 5 nil) nil))
    (label fizzbuzz
      (lambda (n c3 c5 acc)
        (if (eq n 101)
            acc
            (if (eq c3 1)
                (if (eq c5 1)
                    (fizzbuzz (+ n 1) 3 5 (cons 'fizzbuzz acc))
                    (fizzbuzz (+ n 1) 3 (- c5 1) (cons 'fizz acc)))
                (if (eq c5 1)
                    (fizzbuzz (+ n 1) (- c3 1) 5 (cons 'buzz acc))
                    (fizzbuzz (+ n 1) (- c3 1) (- c5 1) (cons n acc)))))))))
 (label rev
   (lambda (lst acc)
     (if (eq lst nil)
         acc
         (rev (cdr lst) (cons (car lst) acc))))))
