// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

package io.github.jichuo1.meguviz.memory.image;

import io.github.jichuo1.meguviz.memory.android.NativeMemoryLease;
import io.github.jichuo1.meguviz.memory.android.ManagedMemoryDomain;
import java.io.BufferedInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.PushbackInputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.FutureTask;

/** Independent file consumer of an installed Memory runtime and JNI adapter. */
public final class JavaImage {
    private static boolean identityProbeLoaded;
    private static volatile String cleanupObservation="NO_DOMAIN_ATTEMPTED";
    private static final long MAX_PIXELS = 8L * 1024 * 1024;
    private static final long MAX_BUDGET = 64L * 1024 * 1024;
    // Divisible by three and less than the JNI staging limit.
    private static final int TRANSFER_BYTES = 24 * 1024;
    private static native String[] nativeModulePaths();

    private static IllegalStateException status(String action, long code) {
        return new IllegalStateException(action + " failed: " + code);
    }
    interface PressureSubmitter { long submit(); }
    static long submitPressureWithRetry(PressureSubmitter submitter, Runnable busy, long deadline) throws InterruptedException {
        while (System.nanoTime()-deadline<0) {
            long ticket=submitter.submit();
            if(ticket>0) return ticket;
            if(ticket!=-6) throw status("submit pressure",-ticket);
            busy.run();
            if(System.nanoTime()-deadline<0) Thread.sleep(2);
        }
        throw new IllegalStateException("pressure admission not confirmed before deadline");
    }
    private static final class Session implements AutoCloseable {
        private ManagedMemoryDomain domain;
        private ManagedMemoryDomain.Allocation owner;
        private ManagedMemoryDomain.Lease lease;
        private ManagedMemoryDomain.Pressure pressure;
        private long peak;
        private long pressureSnapshots, ticketQueries, domainSnapshots, pressureBusyRejections;
        private long pressureSnapshotLongs, ticketResultLongs, domainSnapshotLongs;
        private long deferredBusyDelta, trimSuccessDelta, postReleaseBacking;
        private boolean finalSnapshotVerified;
        static Session open(long bytes, long budget, boolean system, boolean livePressure) {
            Session result = new Session();
            cleanupObservation="UNKNOWN_CREATION";
            try {
                result.domain=system?ManagedMemoryDomain.system(budget):ManagedMemoryDomain.arena(budget,65536);
                cleanupObservation="NOT_CONFIRMED";
                if(livePressure) result.pressure=result.domain.attachPressure(budget/2,0);
                result.owner=result.domain.allocate(bytes,64);
                result.lease=result.owner.borrowWrite(0,bytes);
                result.releaseOwnerOnce();
                if(!livePressure) result.domain.beginClose();
                long[] held=result.domain.snapshot();
                int expectedState=livePressure?ManagedMemoryDomain.OPEN:ManagedMemoryDomain.CLOSING;
                if(result.domain.state()!=expectedState || held==null || held.length!=10 ||
                    held[0]!=expectedState || (livePressure?held[1]!=0:(held[1]!=0 && held[1]!=1)) ||
                    held[7]!=bytes || held[8]!=1 || held[9]!=1)
                    throw new IllegalStateException("closing domain did not retain the image lease");
                return result;
            } catch (RuntimeException | Error error) {
                try { result.close(); } catch (RuntimeException | Error cleanup) { error.addSuppressed(cleanup); }
                throw error;
            }
        }
        private long[] pressureSnapshot() {
            ++pressureSnapshots;
            long[] value=pressure.snapshot();
            if(value==null || value.length<18) throw new IllegalStateException("pressure snapshot unavailable");
            pressureSnapshotLongs+=value.length;
            return value;
        }
        private long[] domainSnapshot() {
            ++domainSnapshots;
            long[] value=domain.snapshot();
            if(value==null || value.length!=10) throw new IllegalStateException("domain snapshot unavailable");
            domainSnapshotLongs+=value.length;
            return value;
        }
        private void awaitApplied(int level) throws InterruptedException {
            long deadline=System.nanoTime()+10_000_000_000L;
            long ticket=submitPressureWithRetry(()->pressure.submit(level),()->++pressureBusyRejections,deadline);
            while(System.nanoTime()-deadline<0) {
                ++ticketQueries;
                long[] result=pressure.eventResult(ticket);
                if(result==null || result.length!=4 || result[2]!=ticket)
                    throw new IllegalStateException("pressure event result unavailable");
                ticketResultLongs+=result.length;
                if(result[0]==ManagedMemoryDomain.Pressure.EVENT_APPLIED) {
                    if(result[1]!=0 || result[3]<=0) throw new IllegalStateException("inconsistent applied pressure event");
                    return;
                }
                if(result[0]!=ManagedMemoryDomain.Pressure.EVENT_QUEUED)
                    throw new IllegalStateException("pressure event did not apply: "+result[0]+" status="+result[1]);
                Thread.sleep(2);
            }
            throw new IllegalStateException("pressure event application not confirmed");
        }
        private void applyCritical() throws InterruptedException {
            long[] before=pressureSnapshot();
            awaitApplied(ManagedMemoryDomain.Pressure.CRITICAL);
            long deadline=System.nanoTime()+10_000_000_000L;
            long[] observed;
            do {
                observed=pressureSnapshot();
                if(observed[17]>before[17]) throw new IllegalStateException("pressure trim failed");
                if(observed[16]>before[16]) break;
                Thread.sleep(2);
            } while(System.nanoTime()-deadline<0);
            deferredBusyDelta=observed[16]-before[16];
            if(deferredBusyDelta<=0 || observed[7]!=0 || domainSnapshot()[2]!=0)
                throw new IllegalStateException("critical pressure or busy trim not observed");
            ManagedMemoryDomain.Allocation unexpected;
            try { unexpected=domain.allocate(1,1); }
            catch(ManagedMemoryDomain.ManagedException error) {
                if(error.status()!=4) throw error;
                return;
            }
            owner=unexpected;
            releaseOwnerOnce();
            throw new IllegalStateException("zero budget admitted allocation");
        }
        private void releaseLeaseForPressure() throws InterruptedException {
            long deadline=System.nanoTime()+10_000_000_000L;
            while(lease.closeState()!=NativeMemoryLease.CLOSE_RELEASED && System.nanoTime()-deadline<0) {
                int state=lease.closeState();
                if(state==NativeMemoryLease.CLOSE_FAILED) throw status("lease close",lease.closeFailureStatus());
                if(state==NativeMemoryLease.CLOSE_OPEN) {
                    try { lease.close(); }
                    catch(ManagedMemoryDomain.ManagedException error) {
                        if(lease.closeState()!=NativeMemoryLease.CLOSE_OPEN ||
                                (error.status()!=ManagedMemoryDomain.STATUS_CLOSE_GUARD_LIMIT && error.status()!=3)) throw error;
                    }
                }
                if(lease.closeState()!=NativeMemoryLease.CLOSE_RELEASED) Thread.sleep(2);
            }
            if(lease.closeState()!=NativeMemoryLease.CLOSE_RELEASED)
                throw new IllegalStateException("lease close not confirmed");
            lease=null;
        }
        private void finishPressure(boolean system) throws InterruptedException {
            long[] before=pressureSnapshot();
            releaseLeaseForPressure();
            long deadline=System.nanoTime()+10_000_000_000L;
            long[] observed,domainValue;
            do {
                observed=pressureSnapshot(); domainValue=domainSnapshot();
                if(observed[17]>before[17]) throw new IllegalStateException("pressure trim failed");
                if(domainValue[3]==0 && (system || observed[15]>before[15])) break;
                Thread.sleep(2);
            } while(System.nanoTime()-deadline<0);
            trimSuccessDelta=observed[15]-before[15]; postReleaseBacking=domainValue[3];
            if(postReleaseBacking!=0 || (!system && trimSuccessDelta<=0))
                throw new IllegalStateException("quiet release not confirmed");
            awaitApplied(ManagedMemoryDomain.Pressure.NORMAL);
            long[] restored=pressureSnapshot();
            if(restored[7]!=restored[6] || domainSnapshot()[2]!=restored[6])
                throw new IllegalStateException("normal budget restore not confirmed");
            deadline=System.nanoTime()+10_000_000_000L;
            boolean pressureCloseScheduled=false;
            while(!pressureCloseScheduled && System.nanoTime()-deadline<0) {
                try {pressure.beginClose();pressureCloseScheduled=true;}
                catch(ManagedMemoryDomain.ManagedException error) {
                    if(error.status()!=ManagedMemoryDomain.STATUS_WORKER_LIMIT &&
                        error.status()!=ManagedMemoryDomain.STATUS_CLOSE_GUARD_LIMIT && error.status()!=3) throw error;
                    Thread.sleep(2);
                }
            }
            if(!pressureCloseScheduled) throw new IllegalStateException("pressure cleanup worker not admitted");
            int state=pressure.state();
            while(state==ManagedMemoryDomain.CLOSING && System.nanoTime()-deadline<0) {
                Thread.sleep(2); state=pressure.state();
            }
            if(state!=ManagedMemoryDomain.CLOSED) throw new IllegalStateException("pressure close not confirmed: "+state);
            pressure=null;
        }
        private void releaseOwnerOnce() {
            if(owner==null) return;
            try {owner.close();owner=null;}
            catch(ManagedMemoryDomain.ManagedException error) {
                // Java report admission failure is known to happen before the
                // owner token is consumed. Other results may already consume it.
                if(error.status()!=ManagedMemoryDomain.STATUS_CLOSE_GUARD_LIMIT || owner.length()==0) owner=null;
                throw error;
            } catch(RuntimeException | Error error) {owner=null;throw error;}
        }
        @Override public void close() {
            if(domain==null) return;
            Throwable problem=null;
            final long deadline=System.nanoTime()+10_000_000_000L;
            boolean interrupted=Thread.interrupted();
            try {
                while(owner!=null && System.nanoTime()-deadline<0) {
                    try {releaseOwnerOnce();}
                    catch(ManagedMemoryDomain.ManagedException error) {
                        if(owner==null || error.status()!=ManagedMemoryDomain.STATUS_CLOSE_GUARD_LIMIT) {
                            problem=merge(problem,error);break;
                        }
                        try {Thread.sleep(2);} catch(InterruptedException ignored) {interrupted=true;}
                    } catch(RuntimeException | Error error) {problem=merge(problem,error);break;}
                }
                if(owner!=null) problem=merge(problem,new IllegalStateException("owner close not confirmed"));
                if(lease!=null) {
                    while(lease.closeState()!=NativeMemoryLease.CLOSE_RELEASED && System.nanoTime()-deadline<0) {
                        int state=lease.closeState();
                        if(state==NativeMemoryLease.CLOSE_FAILED) {
                            problem=merge(problem,status("lease close",lease.closeFailureStatus()));break;
                        }
                        if(state==NativeMemoryLease.CLOSE_OPEN) {
                            try {lease.close();}
                            catch(ManagedMemoryDomain.ManagedException error) {
                                if(lease.closeState()!=NativeMemoryLease.CLOSE_OPEN ||
                                    (error.status()!=ManagedMemoryDomain.STATUS_CLOSE_GUARD_LIMIT && error.status()!=3)) {
                                    problem=merge(problem,error);break;
                                }
                            } catch(RuntimeException | Error error) {problem=merge(problem,error);break;}
                        }
                        if(lease.closeState()!=NativeMemoryLease.CLOSE_RELEASED) {
                            try {Thread.sleep(2);} catch(InterruptedException error) {interrupted=true;}
                        }
                    }
                    if(lease.closeState()!=NativeMemoryLease.CLOSE_RELEASED)
                        problem=merge(problem,new IllegalStateException("lease close not confirmed"));
                    else lease=null;
                }
                boolean scheduled=false;
                while(!scheduled && System.nanoTime()-deadline<0) {
                    try {domain.beginClose();scheduled=true;}
                    catch(ManagedMemoryDomain.ManagedException error) {
                        if(error.status()!=ManagedMemoryDomain.STATUS_WORKER_LIMIT &&
                            error.status()!=ManagedMemoryDomain.STATUS_CLOSE_GUARD_LIMIT && error.status()!=3) {
                            problem=merge(problem,error);break;
                        }
                        try {Thread.sleep(2);} catch(InterruptedException ignored) {interrupted=true;}
                    } catch(RuntimeException | Error error) {problem=merge(problem,error);break;}
                }
                if(scheduled) {
                    int state=domain.state();
                    while(state==ManagedMemoryDomain.CLOSING && System.nanoTime()-deadline<0) {
                        try {Thread.sleep(2);} catch(InterruptedException ignored) {interrupted=true;}
                        state=domain.state();
                    }
                    if(state==ManagedMemoryDomain.CLOSED) {
                        if(!finalSnapshotVerified) {
                            long[] finalSnapshot=domain.snapshot();
                            if(finalSnapshot==null || finalSnapshot.length!=10 || finalSnapshot[0]!=ManagedMemoryDomain.CLOSED ||
                                finalSnapshot[1]!=2 || finalSnapshot[3]!=0 || finalSnapshot[4]!=0 || finalSnapshot[6]!=0 ||
                                finalSnapshot[7]!=0 || finalSnapshot[8]!=0 || finalSnapshot[9]!=0 || finalSnapshot[5]<0) {
                                problem=merge(problem,new IllegalStateException("final domain accounting unavailable"));
                            } else {
                                peak=finalSnapshot[5];
                                finalSnapshotVerified=true;
                            }
                        }
                        if(finalSnapshotVerified) {
                            try {domain.forgetClosed();cleanupObservation="CLOSED_AND_FORGOTTEN";domain=null;}
                            catch(RuntimeException | Error error) {problem=merge(problem,error);}
                        }
                    } else if(state==ManagedMemoryDomain.QUARANTINED) {
                        problem=merge(problem,status("domain quarantined",domain.failureStatus()));
                    } else problem=merge(problem,new IllegalStateException("domain close not confirmed"));
                } else problem=merge(problem,new IllegalStateException("domain cleanup worker not admitted"));
            } finally {
                if(interrupted) Thread.currentThread().interrupt();
            }
            if (problem instanceof Error) throw (Error) problem;
            if (problem != null) throw (RuntimeException) problem;
        }
    }
    private static Throwable merge(Throwable first,Throwable next) {
        if(first==null) return next;
        first.addSuppressed(next);return first;
    }
    private static boolean whitespace(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
    private static String token(PushbackInputStream input) throws IOException {
        StringBuilder result = new StringBuilder();
        int c;
        while ((c = input.read()) >= 0) {
            if (c == '#') { while ((c = input.read()) >= 0 && c != '\n') {} continue; }
            if (!whitespace(c)) { result.append((char)c); break; }
        }
        while ((c = input.read()) >= 0) {
            if (whitespace(c)) {
                if (c == '\r') { int next = input.read(); if (next >= 0 && next != '\n') input.unread(next); }
                break;
            }
            if (result.length() >= 32) throw new IOException("oversized PPM token");
            result.append((char)c);
        }
        if (result.length() == 0) throw new IOException("truncated PPM header");
        return result.toString();
    }
    private static long number(String value) throws IOException {
        if (value.isEmpty()) throw new IOException("invalid PPM number");
        long n = 0;
        for (int i=0;i<value.length();++i) {
            char c=value.charAt(i);
            if (c<'0' || c>'9' || n>(Long.MAX_VALUE-9)/10) throw new IOException("invalid PPM number");
            n=n*10+(c-'0');
        }
        return n;
    }
    private static int readSome(InputStream input, byte[] buffer, int length) throws IOException {
        int count = input.read(buffer, 0, length);
        if (count == 0) { int b=input.read(); if (b<0) return -1; buffer[0]=(byte)b; return 1; }
        return count;
    }
    private static void loadInput(InputStream input, Session session, long bytes, byte[] transfer) throws IOException {
        long offset = 0;
        while (offset < bytes) {
            int count = readSome(input, transfer, (int)Math.min(transfer.length, bytes-offset));
            if (count < 0) throw new IOException("truncated RGB input");
            session.lease.write(offset, transfer, 0, count);
            offset += count;
        }
        if (input.read() != -1) throw new IOException("trailing RGB input");
    }
    private static final class Result {
        final byte[] pixels;
        final long checksum;
        Result(byte[] pixels,long checksum) {this.pixels=pixels;this.checksum=checksum;}
    }
    private static Result calculate(ManagedMemoryDomain.Lease lease, int width, int height, byte[] transfer) throws InterruptedException {
        final int pixels=width*height;
        byte[] luma=new byte[pixels], output=new byte[pixels];
        int position=0;
        while (position < pixels) {
            if (Thread.currentThread().isInterrupted()) throw new InterruptedException("image worker interrupted");
            int batch=Math.min(transfer.length/3,pixels-position), bytes=batch*3;
            lease.read((long)position*3,transfer,0,bytes);
            for (int i=0;i<batch;++i) {
                int j=3*i;
                luma[position+i]=(byte)((77*(transfer[j]&255)+150*(transfer[j+1]&255)+29*(transfer[j+2]&255))>>8);
            }
            position+=batch;
        }
        long checksum=0;
        for (int y=0;y<height;++y) {
            if (Thread.currentThread().isInterrupted()) throw new InterruptedException("image worker interrupted");
            for (int x=0;x<width;++x) {
                int sum=0;
                for (int dy=-1;dy<=1;++dy) for (int dx=-1;dx<=1;++dx) {
                    int yy=dy<0?(y>0?y-1:0):(dy>0&&y+1<height?y+1:y);
                    int xx=dx<0?(x>0?x-1:0):(dx>0&&x+1<width?x+1:x);
                    sum+=luma[yy*width+xx]&255;
                }
                int value=sum/9;
                output[y*width+x]=(byte)value;
                checksum+=value;
            }
        }
        return new Result(output,checksum);
    }
    private static Result onWorker(ManagedMemoryDomain.Lease lease,int width,int height,byte[] transfer) throws Exception {
        // The native lease is already held before the task is constructed or started.
        FutureTask<Result> task=new FutureTask<>(()->calculate(lease,width,height,transfer));
        Thread worker=new Thread(task,"mgmem-java-image");
        worker.start();
        boolean interrupted=false;
        while (worker.isAlive()) {
            try {worker.join();}
            catch (InterruptedException error) {interrupted=true;worker.interrupt();}
        }
        if (interrupted) {Thread.currentThread().interrupt();throw new InterruptedException("image consumer interrupted");}
        try {return task.get();}
        catch (ExecutionException error) {
            Throwable cause=error.getCause();
            if (cause instanceof Exception) throw (Exception)cause;
            if (cause instanceof Error) throw (Error)cause;
            throw new IllegalStateException("worker failed",cause);
        }
    }
    private static String hash(InputStream input) throws Exception {
        MessageDigest digest=MessageDigest.getInstance("SHA-256");
        byte[] bytes=new byte[8192];int count;
        while ((count=input.read(bytes))!=-1) {if (count>0) digest.update(bytes,0,count);}
        char[] digits="0123456789abcdef".toCharArray(),output=new char[64];
        byte[] value=digest.digest();
        for(int i=0;i<value.length;++i) {output[2*i]=digits[(value[i]&255)>>>4];output[2*i+1]=digits[value[i]&15];}
        return new String(output);
    }
    private static String hashFile(Path path) throws Exception {
        try (InputStream stream=Files.newInputStream(path)) {return hash(stream);}
    }
    private static final class Identity {
        final String core,jni,jar,javaClass,managedClass;
        Identity(String core,String jni,String jar,String javaClass,String managedClass) {
            this.core=core;this.jni=jni;this.jar=jar;this.javaClass=javaClass;this.managedClass=managedClass;
        }
    }
    private static String attestClass(Class<?> type,Path jar,String resource) throws Exception {
        if(type.getProtectionDomain()==null || type.getProtectionDomain().getCodeSource()==null)
            throw new IllegalStateException("Java adapter code source unavailable");
        Path loadedJar=Paths.get(type.getProtectionDomain().getCodeSource().getLocation().toURI());
        if(!Files.isSameFile(loadedJar,jar)) throw new IllegalStateException("loaded Java adapter is not from the expected JAR");
        String jarClass,loadedClass;
        try(JarFile file=new JarFile(jar.toFile())) {
            JarEntry entry=file.getJarEntry(resource);
            if(entry==null) throw new IllegalStateException("expected JAR does not contain the adapter class");
            try(InputStream input=file.getInputStream(entry)) {jarClass=hash(input);}
        }
        try(InputStream input=type.getResourceAsStream(type.getSimpleName()+".class")) {
            if(input==null) throw new IllegalStateException("loaded adapter class resource unavailable");
            loadedClass=hash(input);
        }
        if(!jarClass.equals(loadedClass)) throw new IllegalStateException("adapter class bytes do not match the expected JAR");
        return loadedClass;
    }
    private static Identity attest(Path core,Path jni,Path jar) throws Exception {
        synchronized(JavaImage.class) {
            if(!identityProbeLoaded) {System.loadLibrary("mgmem_java_image");identityProbeLoaded=true;}
        }
        String[] loaded=nativeModulePaths();
        if(loaded==null || loaded.length!=2 || loaded[0]==null || loaded[1]==null ||
                !Files.isSameFile(Paths.get(loaded[0]),core) || !Files.isSameFile(Paths.get(loaded[1]),jni))
            throw new IllegalStateException("loaded native modules do not match the expected installed files");
        String prefix="io/github/jichuo1/meguviz/memory/android/";
        String leaseClass=attestClass(NativeMemoryLease.class,jar,prefix+"NativeMemoryLease.class");
        String managedClass=attestClass(ManagedMemoryDomain.class,jar,prefix+"ManagedMemoryDomain.class");
        return new Identity(hashFile(core),hashFile(jni),hashFile(jar),leaseClass,managedClass);
    }
    private static void execute(String[] args) throws Exception {
        if (args.length<2) throw new IllegalArgumentException("usage: JavaImage input.ppm output.pgm [--system] [--budget bytes] [--live-domain-pressure]");
        Path inputPath=Paths.get(args[0]),outputPath=Paths.get(args[1]);
        boolean system=false,livePressure=false;long budget=MAX_BUDGET;
        Path expectedCore=null,expectedJni=null,expectedJar=null;
        for (int i=2;i<args.length;++i) {
            String option=args[i];
            if ("--system".equals(option)) {system=true;continue;}
            if ("--live-domain-pressure".equals(option)) {livePressure=true;continue;}
            if (i+1>=args.length) throw new IllegalArgumentException("unknown or incomplete option");
            if ("--budget".equals(option)) budget=number(args[++i]);
            else if ("--attest-core".equals(option)) expectedCore=Paths.get(args[++i]);
            else if ("--attest-jni".equals(option)) expectedJni=Paths.get(args[++i]);
            else if ("--attest-jar".equals(option)) expectedJar=Paths.get(args[++i]);
            else throw new IllegalArgumentException("unknown or incomplete option");
        }
        if (budget<=0 || budget>MAX_BUDGET) throw new IllegalArgumentException("budget outside supported range");
        int expectedCount=(expectedCore!=null?1:0)+(expectedJni!=null?1:0)+(expectedJar!=null?1:0);
        if(expectedCount!=0 && expectedCount!=3) throw new IllegalArgumentException("all three identity inputs are required");
        Identity identity=expectedCount==3?attest(expectedCore,expectedJni,expectedJar):null;
        int width,height;long rgbBytes;Result result;Session session;
        byte[] transfer=new byte[TRANSFER_BYTES];
        try (PushbackInputStream input=new PushbackInputStream(new BufferedInputStream(Files.newInputStream(inputPath)),1)) {
            if (!"P6".equals(token(input))) throw new IOException("expected a P6 PPM input");
            long w=number(token(input)),h=number(token(input)),max=number(token(input));
            if (max!=255 || w<=0 || h<=0 || w>MAX_PIXELS || h>MAX_PIXELS || w>MAX_PIXELS/h)
                throw new IOException("unsupported dimensions or pixel format");
            long pixels=w*h;rgbBytes=pixels*3;
            width=(int)w;height=(int)h;
            session=Session.open(rgbBytes,budget,system,livePressure);
            try (Session active=session) {
                loadInput(input,active,rgbBytes,transfer);
                if(livePressure) active.applyCritical();
                result=onWorker(active.lease,width,height,transfer);
                if(livePressure) active.finishPressure(system);
            }
        }
        if(!"CLOSED_AND_FORGOTTEN".equals(cleanupObservation)) throw new IllegalStateException("managed image domain cleanup not confirmed");
        // The Java result survives the native lease; do not overwrite an existing file.
        try (OutputStream output=Files.newOutputStream(outputPath,StandardOpenOption.CREATE_NEW,StandardOpenOption.WRITE)) {
            output.write(("P5\n"+width+" "+height+"\n255\n").getBytes(StandardCharsets.US_ASCII));
            output.write(result.pixels);
        }
        System.out.println("{\"consumer\":\"java_ppm_luma_box_blur\",\"success\":true,\"mode\":\""+
            (system?"system":"arena")+"\",\"pixels\":"+((long)width*height)+",\"checksum\":"+result.checksum+
            ",\"native_peak_backing_bytes\":"+session.peak+",\"native_final_backing_bytes\":0"+
            ",\"native_initialized_bytes\":"+rgbBytes+",\"source_to_java_bytes\":"+rgbBytes+
            ",\"java_to_native_staging_bytes\":"+rgbBytes+",\"staging_to_native_backing_bytes\":"+rgbBytes+
            ",\"native_to_java_bytes\":"+rgbBytes+",\"java_luma_and_output_bytes\":"+(2L*width*height)+
            ",\"transfer_buffer_bytes\":"+TRANSFER_BYTES+",\"lease_before_enqueue\":true,\"managed_cleanup\":\""+cleanupObservation+"\",\"identity_probe_loaded\":"+identityProbeLoaded+
            (livePressure?",\"pressure_mode\":\"LIVE_SYNTHETIC\",\"pressure_critical\":\"APPLIED\",\"pressure_restore\":\"APPLIED\",\"pressure_budget_after_critical\":0,\"pressure_denied\":true"+
                ",\"pressure_deferred_busy_delta\":"+session.deferredBusyDelta+",\"pressure_trim_success_delta\":"+session.trimSuccessDelta+
                ",\"pressure_post_release_backing\":"+session.postReleaseBacking+",\"pressure_arena_reclaimed\":"+(!system)+
                ",\"pressure_snapshot_calls\":"+session.pressureSnapshots+",\"pressure_ticket_query_calls\":"+session.ticketQueries+
                ",\"pressure_submit_busy_rejections\":"+session.pressureBusyRejections+
                ",\"pressure_domain_snapshot_calls\":"+session.domainSnapshots+",\"pressure_snapshot_long_elements\":"+session.pressureSnapshotLongs+
                ",\"pressure_ticket_long_elements\":"+session.ticketResultLongs+",\"pressure_domain_long_elements\":"+session.domainSnapshotLongs+
                ",\"pressure_observation_java_long_payload_bytes\":"+
                    (8L*(session.pressureSnapshotLongs+session.ticketResultLongs+session.domainSnapshotLongs)):"")+
            (identity==null?",\"identity_scope\":\"NOT_CHECKED\"":",\"identity_scope\":\"OS_MODULE_PATH_AND_CURRENT_FILE_HASH\",\"core_sha256\":\""+
                identity.core+"\",\"jni_sha256\":\""+identity.jni+"\",\"java_jar_sha256\":\""+identity.jar+"\",\"java_class_sha256\":\""+identity.javaClass+
                "\",\"managed_class_sha256\":\""+identity.managedClass+"\"")+
            ",\"scope\":\"HOST_FUNCTIONAL_NOT_PERFORMANCE\"}");
    }
    public static void main(String[] args) {
        try {execute(args);}
        catch (Throwable error) {
            System.err.println("Java image consumer: "+error.getClass().getSimpleName()+": "+error.getMessage());
            for (Throwable suppressed:error.getSuppressed()) System.err.println("cleanup: "+suppressed.getClass().getSimpleName()+": "+suppressed.getMessage());
            System.err.println("managed_cleanup="+cleanupObservation);
            System.exit(1);
        }
    }
}
