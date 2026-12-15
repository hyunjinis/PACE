#!/bin/bash
pkt=1024
dur=360
worker=orin4@192.168.0.X
pass=0000
img=$(kubectl get pod p1 --namespace=default -o jsonpath='{.spec.containers[0].image}')
out=p${pkt}_event

mkdir $out
echo $pkt $dur

started=""
start=$(date +%s)
while [ $(( $(date +%s) - start )) -lt $dur ]
do
        pods=$(kubectl get pods --namespace=default --field-selector=status.phase=Running -o name | cut -d/ -f2 | tr "\n" " ")
        [ -z "$pods" ] && continue

        # Pod created: add tools container and start netperf
        for pod in $pods
        do
                if ! echo " $started " | grep -q " $pod "
                then
                        echo "$(date +%H:%M:%S.%3N) found $pod $(kubectl get pod $pod --namespace=default -o jsonpath='{.spec.containers[0].image}')" >> $out/events.txt
                        if ! kubectl get pod $pod --namespace=default -o jsonpath='{.spec.ephemeralContainers[*].name}' | grep -q tools
                        then
                                kubectl debug $pod --namespace=default -c tools --image=$img -- sleep infinity > /dev/null
                        fi
                        until kubectl exec $pod -c tools --namespace=default -- true 2> /dev/null
                        do
                                sleep 0.5
                        done
                        kubectl exec $pod -c tools --namespace=default -- \
                                sh -lc 'nice -n 0 netperf -H 192.168.0.5 -p 12865 -l 600 -- -m '"${pkt}"' ' > /dev/null &
                        echo "$(date +%H:%M:%S.%3N) netperf $pod" >> $out/events.txt
                        started="$started $pod"
                fi
        done

        # Pod deleted
        for pod in $started
        do
                if ! echo " $pods " | grep -q " $pod "
                then
                        echo "$(date +%H:%M:%S.%3N) gone $pod" >> $out/events.txt
                        started=$(echo " $started " | sed "s/ $pod / /")
                fi
        done

        # Collect data every 3 seconds
        t=$(date +%H:%M:%S.%3N)
        echo "$(( $(date +%s) - start ))s $t" $pods
        jobs=""
        for pod in $pods
        do
                (echo "$t $pod $(timeout 10 kubectl exec $pod -c tools --namespace=default -- vnstat -tr 3 | awk '/tx/ {print $2, $3}')" >> $out/vnstat.txt) &
                jobs="$jobs $!"
        done
        (timeout 10 sshpass -p $pass ssh -o StrictHostKeyChecking=no $worker "mpstat 3 1" | awk '/Average/ {print "'"$t"'", 100 - $NF}' >> $out/mpstat.txt) &
        jobs="$jobs $!"
        wait $jobs
done

# Stop netperf
sshpass -p $pass ssh -o StrictHostKeyChecking=no $worker "echo $pass | sudo -S killall netperf"
