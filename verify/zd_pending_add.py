#!/usr/bin/env python3
"""zd_pending_add.py -- insert one row at the TOP of td5mod/src/td5re/pending_to_test.csv
(QUOTE_ALL, CRLF), status "pending".  py -3.12 -I verify/zd_pending_add.py "<summary>" "<detail>" """
import csv, io, os, sys

P = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                 'td5mod', 'src', 'td5re', 'pending_to_test.csv')
summary, detail = sys.argv[1], sys.argv[2]
raw = open(P, 'rb').read().decode('utf-8')
rows = list(csv.reader(io.StringIO(raw)))
rows.insert(1, [summary, detail, 'pending'])
out = io.StringIO()
csv.writer(out, quoting=csv.QUOTE_ALL, lineterminator='\r\n').writerows(rows)
open(P, 'wb').write(out.getvalue().encode('utf-8'))
print('pending row added (%d rows)' % (len(rows) - 1))
